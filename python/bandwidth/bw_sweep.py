#!/usr/bin/env python3
"""bw_sweep - sweep the CXL.cache bandwidth matrix via bin/bw_run.

File:        python/bandwidth/bw_sweep.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Goal-2 (bandwidth) sweeper.  Each *cell* is one bin/bw_run process: one
    traffic class (actor + direction + hint + setup state + target memory) at
    one working-set size.  bw_run owns the whole cell end-to-end (allocation,
    PA resolution, TGEN driving, PMON, CSV append), so this script only builds
    argv, runs it, and handles recovery.

    Why a size ladder: a single working-set size is a latency benchmark, not a
    bandwidth one (doc/bandwidth_test_plan.md 3.1).  Sweeping the size is also
    how the DCOH capacity knee is found - the dcoh_hit cases get a finer
    ladder for exactly that reason.

    Recovery ladder: a wedged traffic generator is usually recoverable with
    `tgen_test --reset-only`, but a PCIe reset CLEARS the PCIe COMMAND
    register, after which every later MMIO silently fails and every remaining
    cell returns garbage.  So the BAR is re-armed after every reset, and once
    before the first cell.  This exact cascade is a known failure mode in this
    project (see CLAUDE.md "Gotchas").

    Output goes under log/ only - never result/ (repo rule; the user hand-picks
    results into result/).

Usage:
    sudo python3 python/bandwidth/bw_sweep.py [--bdf BDF] [--out-dir DIR]
        [--cases LIST] [--sizes LIST] [--quick] [--trace|--no-trace]
        [--pmon] [--chain safe|queued] [--dry-run]
    python3 python/bandwidth/bw_sweep.py --selftest      # no root, no hardware
"""
from __future__ import annotations

import argparse
import csv
import datetime
import io
import json
import math
import os
import shlex
import signal
import subprocess
import sys
import time

KiB = 1024
MiB = 1024 * 1024
GiB = 1024 * 1024 * 1024

DEFAULT_BDF = "0000:bd:00.1"
CELL_TIMEOUT_S = 600

# ---------------------------------------------------------------------------
# CSV schema - the fixed contract with bin/bw_run.  Do not reorder.
# ---------------------------------------------------------------------------

BW_CSV_COLUMNS = [
    "case", "topology", "hint", "state_setup",
    "times", "lines", "working_set_bytes", "seconds",
    "issued_ops", "completed_ops", "issue_mops", "complete_mops", "equiv_gibs",
    "p50_issue_complete_ns", "p95_issue_complete_ns", "p99_issue_complete_ns",
    "cha_tor_inserts", "cha_tor_occupancy", "sf_lookup", "dir_lookup",
    "snoops_sent", "snoop_resp_lnd", "upi_traffic",
    "clst_h2d", "hdm_ar", "hdm_aw",
    "notes",
]

# Everything else in BW_CSV_COLUMNS is numeric.  A numeric field may be the
# EMPTY STRING, meaning "not measured" - that is not zero, and must never be
# coerced to zero (an unmeasured counter plotted as 0 is a fabricated result).
BW_TEXT_COLUMNS = {"case", "topology", "hint", "state_setup", "notes"}

# ---------------------------------------------------------------------------
# bin/bw_run CLI surface - used to validate generated argv in --selftest.
# ---------------------------------------------------------------------------

# A hand-maintained mirror of bin/bw_run's CLI, used ONLY by _selftest_argv to
# reject a flag this file might emit that the binary would not accept.  It has
# to be kept in step with src/bandwidth/bw_run.c's parse_args() by hand; when it
# drifts, the failure is a case that cannot be run rather than a wrong number.
# (It had drifted: --src-cap-bytes, --src-no-cap, --cold-settle-us and
# --device-bias existed in the binary and not here, which made them unreachable
# from any case.  Fixed together with --ports.)
BW_RUN_VALUE_FLAGS = {
    "--bdf", "--actor", "--dir", "--hint", "--target", "--ws-bytes",
    "--window-bytes", "--hp",
    "--loops", "--max-times", "--ports", "--setup", "--repeat-with-setup",
    "--repeat-warmup-ms", "--chain",
    "--src-cap-bytes", "--cold-settle-us",
    "--trace-window",
    "--pmon-group", "--threads", "--duration-ms", "--op-socket", "--cpus",
    "--case", "--csv", "--notes", "--tag",
}
BW_RUN_BOOL_FLAGS = {"--serialize", "--axi-sample", "--imc", "--nt", "--dry-run",
                     "--allow-device-hdm", "--cold-pass", "--src-no-cap",
                     "--device-bias"}


# ---------------------------------------------------------------------------
# Size / notes / CSV parsing helpers (shared with plot_bw.py)
# ---------------------------------------------------------------------------

def parse_size(text) -> int:
    """'256K' / '1M' / '2MiB' / '1G' / '4096' -> bytes.  Binary units."""
    if isinstance(text, (int, float)):
        return int(text)
    s = str(text).strip().replace("_", "")
    if not s:
        raise ValueError("empty size")
    mult = 1
    low = s.lower()
    for suffix, m in (("kib", KiB), ("mib", MiB), ("gib", GiB),
                      ("kb", KiB), ("mb", MiB), ("gb", GiB),
                      ("k", KiB), ("m", MiB), ("g", GiB), ("b", 1)):
        if low.endswith(suffix):
            mult = m
            s = s[: len(s) - len(suffix)]
            break
    s = s.strip()
    if not s:
        raise ValueError("size has a unit but no number")
    val = float(s)
    if val <= 0:
        raise ValueError("size must be positive")
    return int(round(val * mult))


def fmt_size(nbytes) -> str:
    """Inverse of parse_size for labels: 262144 -> '256K'."""
    n = int(nbytes)
    for unit, m in (("G", GiB), ("M", MiB), ("K", KiB)):
        if n >= m and n % m == 0:
            return "%d%s" % (n // m, unit)
    return "%dB" % n


def parse_notes(text) -> dict:
    """'duty=0.99;mops_wall=280.1;err=0' -> dict of str->str (order kept)."""
    out = {}
    if not text:
        return out
    for item in str(text).split(";"):
        item = item.strip()
        if not item:
            continue
        key, sep, val = item.partition("=")
        out[key.strip()] = val.strip() if sep else ""
    return out


def _num(text):
    """Numeric CSV cell -> float, or None when the field was not measured."""
    if text is None:
        return None
    s = str(text).strip()
    if not s:
        return None
    try:
        return float(s)
    except ValueError:
        return None


def parse_bw_csv(path_or_stream) -> list:
    """Read a bw_run CSV into rows of {column: str|float|None}.

    Text columns stay str; numeric columns become float or None.  Unknown
    extra columns are kept verbatim as str so a future bw_run column does not
    break older tooling.
    """
    if hasattr(path_or_stream, "read"):
        return _parse_bw_csv_stream(path_or_stream)
    with open(path_or_stream, newline="") as f:
        return _parse_bw_csv_stream(f)


def _parse_bw_csv_stream(f) -> list:
    rows = []
    for raw in csv.DictReader(f):
        row = {}
        for key, val in raw.items():
            if key is None:          # ragged row: extra cells, ignore
                continue
            if key in BW_TEXT_COLUMNS or key not in BW_CSV_COLUMNS:
                row[key] = "" if val is None else str(val)
            else:
                row[key] = _num(val)
        for key in BW_CSV_COLUMNS:   # short row: fill missing columns
            if key not in row:
                row[key] = "" if key in BW_TEXT_COLUMNS else None
        row["notes_kv"] = parse_notes(row.get("notes", ""))
        rows.append(row)
    return rows


# ---------------------------------------------------------------------------
# Case table
# ---------------------------------------------------------------------------

# Streaming ladder for OPEN-LOOP bandwidth.
#
# Lower bound is 2 MiB and that bound is measured, not arbitrary.  The traffic
# generator has no address-wrap mode, so one TGEN task can only walk a single
# contiguous PA run; a small working set therefore means many tiny tasks, and
# the host requeue cost stops being amortized.  Measured duty (= engine busy /
# wall) on this box, rd/shared, 4 KiB pages:
#
#     4 KiB 0.037 | 16 KiB 0.042 | 64 KiB 0.038 | 256 KiB 0.198 | 1 MiB 0.303
#     2 MiB .. 64 MiB (2 MiB pages): 0.9997 - 1.0000
#
# Below 2 MiB the number produced is host-requeue throughput, not device
# throughput, so those points are excluded from the bandwidth curves rather
# than published as a fake knee.  NOTE: that limit is a property of sizing
# the ALLOCATION (--ws-bytes).  The WINDOW_LADDER below sidesteps it by
# always allocating >= 2 MiB and walking only a --window-bytes prefix, which
# is how the open-loop bend down to 4 KiB is measured.  The device cache
# regime is also characterized by the serialized latency ladder (exact at
# any size).
STREAM_LADDER = [2 * MiB, 4 * MiB, 8 * MiB, 16 * MiB, 32 * MiB, 64 * MiB]

# Serialized per-op LATENCY ladder - this is what resolves the DCOH capacity
# knee.  One outstanding request at a time, so fpga_cycles/ops IS the per-op
# latency and the tiny-task requeue cost sits outside the measured window.
# Reaches down to 4 KiB (64 lines) because the hit plateau lives there.
KNEE_LADDER = [4 * KiB, 8 * KiB, 16 * KiB, 32 * KiB, 64 * KiB, 128 * KiB,
               256 * KiB, 512 * KiB, 1 * MiB, 2 * MiB, 4 * MiB, 8 * MiB]

# WINDOWED open-loop ladder - the bend curve (bw_window_bend.png).
#
# Unlike STREAM_LADDER (which sizes the ALLOCATION with --ws-bytes and
# therefore cannot go below 2 MiB without 4 KiB-page fragmentation), every
# point here allocates >= 2 MiB of hugetlb-backed, PA-contiguous buffer and
# walks only the first N bytes with --window-bytes.  Passes 2..loops revisit
# the same lines, so windows inside the 256 KiB device cache run at the hit
# rate and windows above it fall to the allocation rate - the bend.
#
# Two artifacts remain below ~192 KiB and are quantified, not hidden:
#   - the engine drains all outstanding responses at every task boundary
#     (no address wrap, so a task cannot outlive its window), which taxes the
#     hardware-frame rate of tiny windows;
#   - host requeue caps wall-frame duty (frag.csv: duty 0.41 @ 64 KiB,
#     0.997 @ 192 KiB).
# The nc curve is the control for both: RdCurr never allocates, so any nc
# droop at small windows is pure harness artifact, and the shared/owned gap
# above it is device caching.  Points with duty < 0.9 are drawn hollow.
# 192 K and 384 K are off-power points that resolve the bend's shape around
# the 256 KiB capacity edge.
WINDOW_LADDER = [4 * KiB, 8 * KiB, 16 * KiB, 32 * KiB, 64 * KiB, 128 * KiB,
                 192 * KiB, 256 * KiB, 384 * KiB, 512 * KiB, 1 * MiB,
                 2 * MiB, 4 * MiB, 8 * MiB, 16 * MiB, 32 * MiB, 64 * MiB]
WINDOW_MIN_ALLOC = 2 * MiB

# Host controls run one large size - they are DRAM/CXL.mem reference plateaus,
# not curves.
HOST_WS = 256 * MiB
HOST_THREADS = 8
HOST_DURATION_MS = 3000

# EXCEPTION: host.device_held_line must fit inside the device cache, or most
# lines are simply not device-held and the case measures plain DRAM.  Until the
# knee run pins the real capacity, use the plan's conservative 128 KiB
# (doc/specs/done/2026-08-02-bandwidth-harness-impl-plan.md, Task 9 Step 2).
DEVICE_HELD_WS = 128 * KiB

# Device ops per cell to aim for.  Loops = target/lines, so small working sets
# get many passes and large ones get few - every cell measures a comparable
# amount of work instead of a size-dependent one.
TARGET_DEV_OPS = 200_000_000
MAX_LOOPS = 100_000

# Serialized cells are latency measurements, so they need far fewer ops - but
# enough passes that the unavoidable cold first pass does not dominate the
# average.  loops = max(2, 65536/lines) puts ~65 k ops in every cell, which at
# 4 KiB (64 lines) is 1024 passes (cold pass = 0.1% of the average) and at
# 8 MiB is the floor of 2 passes.
TARGET_SER_OPS = 65536
MIN_SER_LOOPS = 2
# Split any single TGEN task larger than this.  The engine's per-task cycle
# counter is 32-bit (~10.7 s at 400 MHz) and a split also bounds the requeue
# granularity so one stalled task cannot eat the whole cell.
DEV_MAX_TIMES = 262144


def _dev(name, dirn, hint, setup, target, ladder="stream", serial=False):
    return {
        "name": name, "kind": "device", "ladder": ladder, "serial": serial,
        "flags": ["--actor", "device", "--dir", dirn, "--hint", hint,
                  "--setup", setup, "--target", target],
    }


def _ser(name, dirn, hint, setup, target):
    """A serialized per-op LATENCY cell on the knee ladder.  One outstanding
    request, so the reported rate inverts directly to ns/op."""
    return _dev(name, dirn, hint, setup, target, ladder="knee", serial=True)


def _win(name, dirn, hint, setup, target):
    """A windowed OPEN-LOOP cell on the window ladder: allocation is always
    >= WINDOW_MIN_ALLOC (hugetlb, PA-contiguous), --window-bytes sets the
    walked prefix.  No companions: the >= 2 MiB points duplicate the
    cold_stream cells, which already carry trace / PMON evidence."""
    case = _dev(name, dirn, hint, setup, target, ladder="window")
    case["companions"] = False
    return case


# ---------------------------------------------------------------------------
# Targeted-pressure corners (doc/specs/2026-08-08-bw-targeted-pressure-replan.md)
# ---------------------------------------------------------------------------
#
# These are NOT ladders.  Each is one corner of the SOURCE axis - "where does
# the line live when the device asks for it" - measured at a fixed window, so
# the only thing that differs between a corner and its baseline is the source.
# A corner measured at a different window than its baseline would confound the
# source with the device-cache geometry, which is the whole reason the window
# is pinned here rather than swept.
#
# Holder cores.  Socket 1 (the device's own socket, display label LS) has
# physical cores 32-63; socket 0 (RS) has 0-31.  36..43 are eight distinct
# physical cores on socket 1 - not SMT siblings, which share one L2 and would
# make "k cores" a lie.
SRC_CPUS_S1 = [36, 37, 38, 39, 40, 41, 42, 43]
SRC_CPUS_S0 = [4, 5, 6, 7, 8, 9, 10, 11]

# The core-forward corners run at 1 MiB.  That is a real constraint, not a
# round number: the private L2 is 2 MiB, so 1 MiB is the largest set one core
# can hold entirely in L2 with margin.  Push it to 2 MiB and the corner becomes
# a core-M / LLC-M mixture - exactly the confound that made the historical
# 8 MiB host_M_dirty cell bimodal (277 vs 398 Mops/s).
SRC_WINDOW = 1 * MiB
# The LLC corner needs a set far larger than L2 so that, after the holder
# self-evicts, it is unambiguously LLC-resident with no core copy.
LLC_WINDOW = 8 * MiB

# Repeats for the initial-state (consuming-corner) variant.  Each repeat is one
# re-established pass, so this trades run time for a number that describes the
# state the corner is NAMED for rather than the state the stream leaves behind.
SRC_REPEATS = 12

# Warm-up for --cold-curves repeat cells, in ms of discarded (re-establish,
# pass) loops before the measured reps.  3000 ms covers the ~2.5 s the PCU
# needs before the holder's snoop responses run at the settled clock.
COLD_WARMUP_MS = 3000


def src_consumes(dirn, hint, setup):
    """Does the measured stream DESTROY the source state it is named for?

    This is replan §P3, and it is arithmetic rather than prediction.  A stream
    is thousands of passes; a state destroyed on the first touch contributes
    ~1/12207 of the ops, so the steady-state number describes whatever the
    stream converged to, NOT the corner in the cell's name.  Recording it per
    cell is what stops the analysis quietly reading a steady-state row as an
    initial-state result.

      "no"      stationary: every pass re-exercises the same source path.
      "yes"     consuming: only --repeat-with-setup gives the named state.
      "once"    a one-way transition on pass 1 (E -> S/F), so the steady state
                is a DIFFERENT but still well-defined corner.

    `nc` (RdCurr) is stationary on a DRAM-homed M or S source - settled
    measurement: an M holder stays fully M, both sockets.  It
    is NOT stationary on an E source, because SnpData hitting E answers
    RspSFwd and leaves the line shared.
    """
    if dirn == "wr":
        return "yes"                       # every write invalidates its source
    if hint != "nc":
        return "yes"                       # RdShared/RdOwn downgrade and allocate
    if "host_shared:" in setup:
        return "once"                      # E -> S/F on the first snoop
    return "no"


def _src(name, hint, setup, window=SRC_WINDOW, dirn="rd", target="dram:1",
         repeat=0):
    """One fixed-window device corner with a named host-side SOURCE state.

    Allocation is pinned at >= 2 MiB exactly as the window ladder does, so the
    buffer stays hugetlb-backed and PA-contiguous; only the walked prefix is
    the working set.  The setup honours that same window, so a 1 MiB corner
    parks 1 MiB in a core - not the whole 2 MiB allocation, which would
    self-evict out of the 2 MiB L2 and destroy the premise.
    """
    flags = ["--actor", "device", "--dir", dirn, "--hint", hint,
             "--setup", setup, "--target", target]
    if repeat:
        flags += ["--repeat-with-setup", str(repeat)]
    consumes = src_consumes(dirn, hint, setup)
    # bw_run emits the user notes as ";note=<value>", and parse_notes splits on
    # ';' then partitions on the FIRST '=' - so whatever key comes first here
    # gets swallowed into the value of "note" and is not addressable.  Lead
    # with an inert marker so every key that the analysis actually reads
    # (source / consumes / measures) survives as its own key.
    flags += ["--notes", "src;source=%s;consumes=%s;measures=%s"
              % (setup, consumes, "initial" if repeat else "steady")]
    return {"name": name, "kind": "device", "ladder": "window", "serial": False,
            "flags": flags, "sizes": [window], "consumes": consumes,
            # The witness companion carries the SRC PMON group; the headline
            # cell carries --imc so every row has its CAS witness inline.
            "companions": "src", "repeat": repeat}


def _host(name, target, op_socket, setup=None, ws=HOST_WS,
          dirn="rd", nt=False, threads=None, sizes=None, cold_pass=False,
          imc=False, hot=False):
    flags = ["--actor", "host", "--dir", dirn, "--target", target,
             "--op-socket", str(op_socket)]
    if nt:
        flags += ["--nt"]
    if cold_pass:
        # Rounds of (CLFLUSHOPT the window, barrier, walk it ONCE), timing only
        # the walk.  Without it the worker re-reads its slice for the whole
        # window and a cache-resident working set reports CACHE bandwidth under
        # the target's name - see HDM_COLD_LADDER.
        flags += ["--cold-pass"]
    if setup:
        flags += ["--setup", setup]
    if imc:
        # The location witness. Only meaningful on a HOST-DRAM target: HDM sits
        # behind CXL.mem, not behind this socket's memory controller, so an HDM
        # row's CAS counters see ambient only. Costs a matched IDLE window, so
        # it is opt-in per row rather than always on.
        flags += ["--imc"]
    case = {"name": name, "kind": "host", "ladder": "host",
            "flags": flags, "sizes": list(sizes) if sizes else [ws]}
    if threads:
        case["threads"] = threads
    if hot:
        # HOT = bw_host's plain loop, which re-reads its slice for the whole
        # window. A working set the cache can hold is served BY CACHE, so the
        # number is a RESIDENCY measurement wearing the target's name. Kept —
        # residency is a real question and it is what showed the Remote-SF
        # asymmetry — but never the default, and never unlabelled.
        case["hot"] = True
    return case


CASES = [
    # --- CXL.cache device-initiated traffic (the actual Goal-2 subject) -----
    _dev("device.RD_NC.host_dram.cold_stream",     "rd", "nc",     "cold", "dram:1"),
    _dev("device.RD_SHARED.host_dram.cold_stream", "rd", "shared", "cold", "dram:1"),
    _dev("device.RD_OWNED.host_dram.cold_stream",  "rd", "owned",  "cold", "dram:1"),
    _dev("device.WR_NC.host_dram.stream",          "wr", "nc",     "cold", "dram:1"),
    _dev("device.WR_OWNED.host_dram.stream",       "wr", "owned",  "cold", "dram:1"),
    # DCOH capacity knee, measured as SERIALIZED per-op latency: one
    # outstanding request, so fpga_cycles/ops IS the per-op latency, exact at
    # any size, with the requeue cost outside the measured window.
    #
    # This used to carry the claim "open-loop bandwidth cannot resolve this
    # knee".  WRONG, corrected 2026-08-07: that is only true when the
    # ALLOCATION is shrunk below 2 MiB (4 KiB pages -> scattered PA).  The
    # WINDOW_LADDER cases below resolve the same knee in open loop.  Keep both
    # ladders: serialized is exact per size, windowed shows it in throughput.
    #
    # 'nc' is the negative control and it carries the argument: RdCurr never
    # allocates in the DCOH, so if the shared/owned curves drop at small
    # working sets while nc stays flat, the drop is device caching and not some
    # size-dependent artifact of the harness.
    _ser("device.RD_SHARED.knee_latency", "rd", "shared", "cold", "dram:1"),
    _ser("device.RD_OWNED.knee_latency",  "rd", "owned",  "cold", "dram:1"),
    _ser("device.RD_NC.knee_latency",     "rd", "nc",     "cold", "dram:1"),
    # Windowed open-loop BEND curve: hit-rate plateau inside the 256 KiB
    # device cache, allocation-rate floor above it, on one continuous
    # 4 KiB..64 MiB axis.  'nc' is again the never-allocates control.
    _win("device.RD_SHARED.host_dram.window_stream", "rd", "shared", "cold", "dram:1"),
    _win("device.RD_OWNED.host_dram.window_stream",  "rd", "owned",  "cold", "dram:1"),
    _win("device.RD_NC.host_dram.window_stream",     "rd", "nc",     "cold", "dram:1"),
    # Remote-socket control: same request, home on the far socket (adds UPI).
    _dev("device.RD_NC.host_dram_s0.cold_stream", "rd", "nc", "cold", "dram:0"),
    # Dirty-owner control: a pinned LS core leaves every line in M first, so
    # the device read must take the snoop / data-forward / writeback path.
    _dev("device.RD_NC.host_M_dirty",     "rd", "nc",     "host_dirty:36", "dram:1"),
    _dev("device.RD_SHARED.host_M_dirty", "rd", "shared", "host_dirty:36", "dram:1"),

    # --- Host-side controls (plateaus the CXL.cache curves are read against) -
    _host("host.dram_s1.local",  "dram:1", 1),
    _host("host.dram_s1.remote", "dram:1", 0),
    _host("host.hdm.read",       "hdm",    1),          # CXL.mem, not CXL.cache
    _host("host.device_held_line", "dram:1", 1,
          setup="dcoh_warm", ws=DEVICE_HELD_WS),
]


def _shard(k):
    """host_dirty_shard: k cores own DISJOINT 1 KiB blocks of one fixed set."""
    return "host_dirty_shard:%d:%s" % (k, ",".join(str(c) for c in SRC_CPUS_S1[:k]))


def _multi(k, cpus=None):
    """host_shared_multi: k cores each hold EVERY line -> k sharers per line."""
    return "host_shared_multi:%s" % ",".join(str(c) for c in (cpus or SRC_CPUS_S1)[:k])


# --- G2/G3/G4 corner groups -------------------------------------------------
#
# Every corner is run with BOTH rulers (replan §2-P2):
#   nc      = the 400 Mops/s ruler.  Never allocates in the DCOH and, on a
#             DRAM-homed line, does NOT consume the source state (an M holder
#             stays M), so a stream re-exercises the same source path on every
#             pass.  This is the ruler that can actually see a host-side limit.
#   shared  = the 127 Mops/s ruler.  Any host path FASTER than the DCOH
#             allocation clamp is invisible behind it; a path SLOWER than the
#             clamp shows.  A flat 127 is therefore not a null result - it is
#             the finding "this corner's bottleneck is device-side".
SRC_CASES = []

# Baselines.  Same window, same loops, cold source - the ONLY thing that
# differs from the corners below is where the line lives.  Without these at
# matching windows there is nothing to compare a corner against.
for _h in ("nc", "shared"):
    SRC_CASES.append(_src("B.S1.I.CXL_R-%s" % _h, _h, "cold"))
    SRC_CASES.append(_src("B8.S1.I.CXL_R-%s" % _h, _h, "cold", window=LLC_WINDOW))
SRC_CASES.append(_src("BW.S1.I.CXL_W-nc", "nc", "cold", dirn="wr"))

for _h in ("nc", "shared"):
    # A1 - the single-core dirty-forward rate.  vs the B baseline: equal means
    # the forward path is not limiting within this probe's range; lower is the
    # first core-forward capacity number this project has.
    SRC_CASES.append(_src("A1.S1.S1c_M.CXL_R-%s" % _h, _h, "host_dirty:36"))
    # A2 - THE LEVER.  Working set fixed at 1 MiB for every k, so only the
    # number of cores that can answer a snoop changes.  Rate moves with k =>
    # the core is the limiter; flat in k => it is not.
    for _k in (2, 4, 8):
        SRC_CASES.append(_src("A2.S1.S1c_M_k%d.CXL_R-%s" % (_k, _h), _h, _shard(_k)))
    # A3 - clean core copy.  vs A1: equal => merge the corners (same c2c
    # mechanism); different => clean and dirty forwards are different paths.
    SRC_CASES.append(_src("A3.S1.S1c_E.CXL_R-%s" % _h, _h, "host_shared:36"))
    # A4 - LLC-resident dirty, no core copy.  The holder self-evicts its L2, so
    # this is CHA-direct service.  Splits the historical 8 MiB mixture.
    SRC_CASES.append(_src("A4.S1.S1llc_M.CXL_R-%s" % _h, _h, "host_dirty_evict:36",
                          window=LLC_WINDOW))
    # A5 - remote holder: snoop AND data both cross UPI.
    SRC_CASES.append(_src("A5.S1.S0c_M.CXL_R-%s" % _h, _h, "host_dirty:4"))
    # A8 - multi-sharer reads, REOPENED by the v2 audit (§4).  The old collapse
    # rested on latency-world reasoning with no bandwidth measurement.  The
    # witness decides it: CAS ~ 1 = home-served, CAS ~ 0 + sf hits = a core
    # forward from an F-state holder.
    for _k in (2, 4, 8):
        SRC_CASES.append(_src("A8.S1.S%d.CXL_R-%s" % (_k, _h), _h, _multi(_k)))

# G4 writes.  A write CONSUMES its source on the first pass, so each write
# corner is measured twice: as a steady-state stream, and with
# --repeat-with-setup for the initial-state number the corner is named for.
# The write rulers are `nc` (WOWrInvF, posted full-line write-invalidate, does
# not allocate) and `owned` (RdOwnNoData, permission fetch, allocates) - the
# write-side counterparts of the nc/shared read pair, so P2's two-ruler rule
# applies here too.  The replan's G4 table names only -nc; -owned is added
# because the same argument justifies it and a cell costs about 15 s.
for _wh in ("nc", "owned"):
    SRC_CASES.append(_src("W1.S1.S1c_M.CXL_W-%s" % _wh, _wh, "host_dirty:36",
                          dirn="wr"))
    for _k in (2, 4, 8):
        # The fan-out lever: does invalidating k copies per op cost rate?
        SRC_CASES.append(_src("W2.S1.S%d.CXL_W-%s" % (_k, _wh), _wh, _multi(_k),
                              dirn="wr"))
SRC_CASES.append(_src("W1r.S1.S1c_M.CXL_W-nc", "nc", "host_dirty:36", dirn="wr",
                      repeat=SRC_REPEATS))
for _k in (2, 4, 8):
    SRC_CASES.append(_src("W2r.S1.S%d.CXL_W-nc" % _k, "nc", _multi(_k), dirn="wr",
                          repeat=SRC_REPEATS))
# Cross-UPI invalidation: the k sharers live on the far socket.
SRC_CASES.append(_src("W3.S1.S4onS0.CXL_W-nc", "nc",
                      _multi(4, SRC_CPUS_S0), dirn="wr"))
SRC_CASES.append(_src("W3r.S1.S4onS0.CXL_W-nc", "nc",
                      _multi(4, SRC_CPUS_S0), dirn="wr", repeat=SRC_REPEATS))
# Initial-state variants for the corners whose stream consumes their source.
#
# A1r: `shared` downgrades the M holder on pass 1, so the A1 shared row above
# is a host-S corner wearing an M corner's name.  This one is the real thing.
SRC_CASES.append(_src("A1r.S1.S1c_M.CXL_R-shared", "shared", "host_dirty:36",
                      repeat=SRC_REPEATS))
# A3r: even `nc` is not stationary on an E source - SnpData hitting E answers
# RspSFwd and leaves the line shared - so the A3 steady state is really a
# single-sharer S corner.  Useful in itself: §4 already collapses single-sharer
# host-S onto cold DRAM at 397.7, so A3 steady state should reproduce the
# baseline, and that is a free internal consistency check on the whole rig.
for _h in ("nc", "shared"):
    SRC_CASES.append(_src("A3r.S1.S1c_E.CXL_R-%s" % _h, _h, "host_shared:36",
                          repeat=SRC_REPEATS))

CASES += SRC_CASES


# ---------------------------------------------------------------------------
# SOURCE-LOCATED CURVES
# (doc/specs/done/2026-08-08-bw-source-located-curves-plan.md)
# ---------------------------------------------------------------------------
#
# The difference from the SRC_CASES block above is one axis.  Those are FIXED
# window corners: they hold the working set constant and vary the source, which
# answers "is this source path slower than that one at 1 MiB".  These are
# CURVES: they place the lines in a named structure and then sweep the working
# set, so each row shows a plateau (that source path's service rate) and a knee
# (the size at which the placement stops being genuine and the curve has to
# fall - or rise - to the next structure).
#
# Cohet et al. 2026 §VI-A-4 is the placement discipline; the two things added
# here are the ones that reference lacks: a per-point location witness, and a
# window/allocation separation so a capacity knee is not really a 4 KiB-page
# conflict ramp.
#
# Landmarks are the three sizes per row where the witness companions run:
# below / at / above that row's expected capacity edge.  They are stated per
# row rather than derived, because "expected edge" is a claim about a named
# structure (L2 2 MiB, L3 60 MiB, HMC 256 KiB, HDM$ 64 KiB) and the whole point
# of the run is to test it.
# Holder cores per source curve row.  The private L2 is 2 MiB PER CORE, so a
# single-core core-M source tops out at 2 MiB and every ladder point above that
# was really measuring the placement falling apart.  k cores on CONTIGUOUS
# slices (host_dirty_split, not host_dirty_shard) raise it to k x 2 MiB.
#
# Why split and not shard: this part's L2 set index repeats every 128 KiB, so
# under 1 KiB round robin core i touches only 2048/k of the 2048 sets and holds
# window/k bytes in them - exactly the per-set pressure one core walking the
# whole window creates.  Round-robin sharding adds snoop responders, not
# capacity.  See BW_L2_SET_SPAN in src/bandwidth/bw_host.c.
#
# 8 is the length of SRC_CPUS_S0/S1, i.e. every holder core the sweep reserves
# on a socket, and it puts the L2 edge at 16 MiB - inside the existing ladder
# and well below the 60 MiB L3, so the two edges stay separable.
SRC_CURVE_HOLDERS = 8
SRC_L2_CAP        = SRC_CURVE_HOLDERS * 2 * MiB          # 16 MiB at k = 8

SRC_CURVE_EXTRA_L2  = [SRC_L2_CAP * 3 // 4,              # around the k x L2
                       SRC_L2_CAP * 3 // 2]
SRC_CURVE_EXTRA_LLC = [24 * MiB, 48 * MiB, 96 * MiB]     # around the 60 MiB L3
SRC_CURVE_EXTRA_HDM = [48 * KiB, 96 * KiB]               # around the 64 KiB HDM$


def _split(cpus, k=None, mode="dirty"):
    """host_{dirty,llc}_split: k cores, one CONTIGUOUS slice of the window each."""
    k = k or SRC_CURVE_HOLDERS
    return "host_%s_split:%d:%s" % (mode, k, ",".join(str(c) for c in cpus[:k]))

# Device ops per source-curve cell.  Deliberately smaller than TARGET_DEV_OPS
# (200 M): at ~398 Mops/s that is a 0.5 s window, and a CLEAN LLC line has no
# owner defending it, so ambient socket-1 L3 pressure erodes the placement while
# the stream runs.  60 M ops is ~0.15 s - still 60 million samples - and keeps
# the exposure short.  The witness on every point is what makes this checkable
# rather than a hope.
SRC_CURVE_TARGET_OPS = 60_000_000

# Below / at / above the k x L2 edge, so the three witness companions bracket
# the size where the capacity cap starts excluding part of the window.
SRC_L2_LANDMARKS = [SRC_L2_CAP // 4, SRC_L2_CAP, SRC_L2_CAP * 2]

SRC_ROWS = [
    # id        home      setup                             extra ladder
    ("s1_l2",   "dram:1", _split(SRC_CPUS_S1),              SRC_CURVE_EXTRA_L2,
     SRC_L2_LANDMARKS,
     "LS core private L2, M (%d live holders)" % SRC_CURVE_HOLDERS),
    ("s1_llc",  "dram:1", _split(SRC_CPUS_S1, mode="llc"),  SRC_CURVE_EXTRA_LLC,
     [1 * MiB, 32 * MiB, 96 * MiB],
     "LS LLC, clean (CLDEMOTE placement)"),
    ("s1_dram", "dram:1", "cold",                           [],
     [64 * KiB, 2 * MiB, 32 * MiB],
     "LS DRAM, cold (anchor)"),
    ("s0_l2",   "dram:0", _split(SRC_CPUS_S0),              SRC_CURVE_EXTRA_L2,
     SRC_L2_LANDMARKS,
     "RS core private L2, M (%d live holders)" % SRC_CURVE_HOLDERS),
    ("s0_llc",  "dram:0", _split(SRC_CPUS_S0, mode="llc"),  SRC_CURVE_EXTRA_LLC,
     [1 * MiB, 32 * MiB, 96 * MiB],
     "RS LLC, clean (CLDEMOTE placement)"),
    ("s0_dram", "dram:0", "cold",                           [],
     [64 * KiB, 2 * MiB, 32 * MiB],
     "RS DRAM, cold (anchor)"),
    # The HMC row must be warmed with an ALLOCATING hint even when the measured
    # hint is nc, or there is nothing in the device cache to hit and the row
    # silently becomes the cold-DRAM row wearing an HMC name.  That decoupling
    # is the whole reason dcoh_warm grew a hint suffix.
    ("hmc",     "dram:1", "dcoh_warm:shared", [],
     [64 * KiB, 256 * KiB, 2 * MiB],
     "DCOH host-memory cache (256 KiB, 4-way)"),
    ("hdm",     "hdm",    "cold_hdm",        SRC_CURVE_EXTRA_HDM,
     [32 * KiB, 64 * KiB, 8 * MiB],
     "device-attached media / 64 KiB direct-mapped HDM$"),
]

SRC_CURVE_OPS = ("nc", "shared", "owned")

# Rows whose CLEAN-L3 placement needs the clean witness group.  The `src` group
# watches SF_E / SF_S / LLC_M - all three read ~0 for a CLDEMOTE-placed clean
# line, which is indistinguishable from "nothing fired".
SRC_CLEAN_ROWS = {"s1_llc", "s0_llc"}

# Sizes at which a curve also gets a --repeat-with-setup spot cell, i.e. the
# INITIAL-state number rather than the steady state the stream converged to.
# Two different reasons, both measured rather than assumed:
#   * shared / owned CONSUME the source (they downgrade and allocate), so the
#     steady state is a different corner from the one in the name;
#   * the clean-LLC rows decay even under nc, because ambient L3 pressure
#     evicts a line no core is defending (residency measured between ~45 % and
#     ~95 % at fixed settings).  So those rows get nc repeats too.
def src_curve_repeat_sizes(row_id, hint):
    if row_id.endswith("_dram") or row_id == "hmc":
        return []                       # stationary under every hint
    if row_id.endswith("_llc"):
        return [1 * MiB, 8 * MiB, 32 * MiB]
    # The core-M rows get repeats under EVERY hint, nc included.  That is a
    # correction, not caution: nc was assumed stationary here because a device
    # RdCurr leaves a DRAM-homed M holder dirty, and it does -
    # but the 2026-08-08 P0 witnesses show the line does not stay in the CORE.
    # Steady state reads sf ~ 0.00/op with llc_m ~ 0.98/op, i.e. the line has
    # migrated to the L3 in M and the steady-state row is an LLC-M source
    # wearing a core-forward name.  Only the repeat cell measures the forward.
    return list(SRC_L2_LANDMARKS)


def src_curve_sizes(extra):
    return sorted(set(WINDOW_LADDER) | set(extra))


def _srcurve(row, hint):
    row_id, target, setup, extra, landmarks, desc = row
    name = "SRC.%s.RD_%s" % (row_id, hint.upper())
    flags = ["--actor", "device", "--dir", "rd", "--hint", hint,
             "--setup", setup, "--target", target]
    if target == "hdm":
        flags += ["--allow-device-hdm"]
    # Lead with an inert marker: bw_run emits user notes as ";note=<value>" and
    # parse_notes partitions on the FIRST '=', so the first key here would
    # otherwise be swallowed into the value of "note".
    # holders is what makes a row's capacity readable offline: the analyzer
    # derives the expected edge from it rather than from a hardcoded 2 MiB, so
    # a run at a different k is still self-describing.
    holders = len(setup.rsplit(":", 1)[1].split(",")) if "_split:" in setup else 1
    flags += ["--notes", "srcurve;row=%s;source=%s;holders=%d;measures=steady"
              % (row_id, setup, holders)]
    return {
        "name": name, "kind": "device", "ladder": "window", "serial": False,
        "flags": flags, "sizes": src_curve_sizes(extra),
        "target_ops": SRC_CURVE_TARGET_OPS,
        "src_row": row_id, "src_hint": hint, "src_desc": desc,
        "landmarks": landmarks,
        "witness_groups": ([3, 4] if row_id in SRC_CLEAN_ROWS else [3]),
        "repeat_sizes": src_curve_repeat_sizes(row_id, hint),
        "gated_hdm": (target == "hdm"),
        "companions": "srcurve",
        # P0 is the nc family on host sources (the money figure); P1 adds the
        # allocating hints; P2 is the HDM row, which carries the wedge risk and
        # runs last, supervised.
        "phase": ("P2" if target == "hdm"
                  else "P0" if (hint == "nc" or row_id == "hmc") else "P1"),
    }


SRC_CURVE_CASES = [_srcurve(row, hint)
                   for row in SRC_ROWS for hint in SRC_CURVE_OPS]
CASES += SRC_CURVE_CASES


# ---------------------------------------------------------------------------
# HDM ACCESS BANDWIDTH - the two HOST corners
# (doc/specs/2026-08-10-hdm-access-bw-plan.md, corners H-LS and H-RS)
#
# The plan's four corners factor as initiator x second axis.  The two DEVICE
# corners (host bias / device bias) are driven by the traffic generator and
# live in the SRC/HDMSMOKE families; these are the two HOST corners, where the
# initiator is a set of pinned CPU cores and the path is CXL.mem.
#
# Two axes, because they answer two different questions:
#
#   sat  - THREADS is the axis, at one media-bound size.  "How many cores does
#          it take to saturate this path, and what does it saturate AT?"  A
#          single-thread number is a latency proxy, not a bandwidth result;
#          the saturation shape is the actual deliverable (project_goals §3
#          "saturation curves ... not only single-line latency").
#   knee - SIZE is the axis, on socket 0 only, walked across the ~18 MiB
#          Remote-SF cap (hdm_remote_socket_cache_cap.md).  That cap has only
#          ever been measured as residency and latency.  This is the first
#          BANDWIDTH view of it, which is why the ladder is dense either side
#          of 18 MiB rather than the usual power-of-two steps.
#
# EVERY row is --setup none, and that is a safety property rather than a
# default: `none` is the only setup that never opens the FPGA BAR (bw_run.c
# `setup_needs_device`), so this whole family co-runs safely beside a device
# actor in another process.  Two drivers on the one TGEN task FSM is the
# 2026-08-08 power-cycle.
#
# Controls ride the same generator as the measurement: each HDM row has a
# dram:1 and dram:0 twin at the SAME socket, thread count and size, so the
# headline figure is a ratio and the host-side plumbing divides out.
# ---------------------------------------------------------------------------

HDM_SAT_SIZE    = 256 * MiB      # >> 60 MiB LLC: media-bound at every thread
# Up to the socket's full 32 physical cores.  16 is NOT enough: the v1 run
# (log/bw_hdm_v1) had socket-1 HDM reads still climbing near-linearly at 16
# threads (32.5 -> 61.6 GiB/s), so a ladder that stopped there would have
# reported a "peak" that is only the last point measured.  The write arms do
# saturate by 4-8 threads, but they walk the same ladder so every arm is read
# against the same x-axis.
HDM_SAT_THREADS = [1, 2, 4, 8, 16, 24, 32]

# Dense either side of the ~18 MiB Remote-SF cap; 4 MiB and 64 MiB anchor the
# well-below and well-above ends.
HDM_KNEE_LADDER = [4 * MiB, 8 * MiB, 12 * MiB, 16 * MiB, 18 * MiB,
                   20 * MiB, 24 * MiB, 32 * MiB, 64 * MiB]

# The SAME ladder at 2 threads, and it exists because the 8-thread one has a
# confound that only shows up in the data (log/bw_hdm_v1): 8 threads x 2 MiB of
# private L2 = 16 MiB of aggregate private cache, which lands on top of the
# ~18 MiB cap being looked for.  In the v1 run every one of the four curves -
# both sockets, both memory types - fell at 18 MiB, which is the signature of
# the cache edge, not of a device-memory-specific cap.
#
# At 2 threads the aggregate L2 edge moves down to ~4 MiB and the cap, if it is
# real, stays at ~18 MiB.  Separating two features that v1 stacked on top of
# each other is the whole purpose; the ladder is also carried past 64 MiB so
# the LLC (60 MiB) edge is inside the measured range rather than at its end.
HDM_KNEE2_THREADS = 2
HDM_KNEE2_LADDER = [2 * MiB, 4 * MiB, 8 * MiB, 12 * MiB, 16 * MiB, 18 * MiB,
                    20 * MiB, 24 * MiB, 32 * MiB, 48 * MiB, 64 * MiB, 96 * MiB]

# knee3: the same four rows at 1 MiB steps across BOTH edges of the knee2
# curve, plus a tail to 256 MiB.
#
#   2-8 MiB    the aggregate-L2 edge.  If the cache-edge reading of knee2 is
#              right, the fall must land at 2 threads x 2 MiB = 4 MiB.
#   12-20 MiB  knee2 put the Remote-SF fall somewhere between 12 and 16 MiB
#              with nothing in between; this localizes it.
#   ..256 MiB  knee2 ended at 96 MiB, on the falling slope of the LLC edge,
#              so the curve never met its own media floor - the same mistake
#              that made the 8-thread ladder end at 64 MiB while its DRAM
#              control still read 207 GiB/s of cache hits.  The tail closes
#              the curve onto the saturation-family floor.
#
# WHY --hp 4K, deliberately, for this family only: a hugetlb mapping must be a
# whole number of 2 MiB pages, and bw_alloc rounds the request UP (bw_alloc.c
# round_up(bytes, hp)) - so on 2M pages, 13 MiB silently becomes 14 MiB and
# the odd-size half of the ladder measures its even neighbor.  On 4 KiB pages
# every 1 MiB step is exact.  A host stream needs no PA contiguity (that is a
# device-actor constraint), both twins of every ratio share the page size, and
# the even sizes overlap knee2's 2M-page points as a cross-check.
HDM_KNEE3_LADDER = [s * MiB for s in
                    (2, 3, 4, 5, 6, 7, 8, 10, 12, 13, 14, 15, 16, 17, 18, 19,
                     20, 22, 24, 32, 48, 64, 96, 128, 256)]

# knee4: 512 KiB steps across 8-13 MiB, the one region knee3 left coarse - it
# jumped 8 -> 10 -> 12 MiB, which is exactly where its own verdict landed
# ("holds through 10, halved by 12").
#
# The point of this family is a NUMBER, not a shape.  A snoop filter is a
# fixed hardware structure, so its capacity should be a fixed line count, and
# a line count is what this ladder is sized to resolve: 512 KiB = 8192 lines,
# so the cap is bracketed to +/- 8192 entries instead of knee3's +/- 32768.
#
# Every point is run REPS times and the analysis takes the median.  A single
# 3 s window in the partial-hit region varies by tens of percent (knee3 read
# 30.6/34.5/38.3/27.8 GiB/s at 12/13/14/15 MiB), and a capacity claimed to one
# ladder step needs the noise averaged out rather than quoted.
HDM_KNEE4_REPS   = 3

# knee5: knee4's sizes walked LARGEST-FIRST, and it is a control rather than a
# curve.  The Remote SF is lazily maintained - a copy that goes away leaves its
# entry behind, and only capacity back-invalidation reclaims it.
# So an ASCENDING ladder pollutes itself: by the time it reaches its
# largest size, every earlier cell's lines are still holding entries, and the
# measured capacity is biased DOWN.  Measured directly in log/bw_hdm_v1: three
# back-to-back repeats of the ascending ladder fell 57.8 -> 43.4 -> 38.5 GiB/s
# averaged over its 11 sizes, monotonically.
#
# Descending order inverts the bias: the largest size is measured on the
# cleanest filter it will ever see.  If capacity is a fixed structure, the two
# orders must bracket it, and the descending one is the better estimate at the
# sizes that matter.
HDM_KNEE4_LADDER = [k * KiB for k in
                    (8192, 8704, 9216, 9728, 10240, 10752, 11264, 11776,
                     12288, 12800, 13312)]

# ---------------------------------------------------------------------------
# cold: THE SAME SIZE LADDER, WITH EVERY POINT ACTUALLY FETCHED FROM MEMORY.
#
# Everything above (knee..knee5) shares one property that is easy to miss and
# fatal to over-read: bw_host's worker re-reads its slice for the whole 3 s
# window, so a working set that fits in cache is served BY CACHE after pass 1.
# In log/bw_hdm_v1 at 2 threads that gives 279 GiB/s at 2 MiB and 66 GiB/s at
# 8-48 MiB - L2 and LLC bandwidth respectively - and HDM is indistinguishable
# from DRAM across both, because in that region NEITHER curve is touching its
# memory.  Only the tail of those ladders is a memory number.
#
# This family removes the confound instead of annotating it: --cold-pass makes
# each round (flush the window, barrier, walk it exactly once) and times only
# the walk, so every measured byte comes from HDM/DRAM at EVERY size.  The
# expected shape is therefore FLAT at the media rate, and that flatness is the
# result: it says the entire 287 -> 8 GiB/s fall of the hot ladder is host
# cache emptying, not anything about CXL.mem.
#
# Read the two families together, never one as the other:
#   knee*  - how much of a working set the socket can KEEP (residency)
#   cold   - how fast memory SERVES it when nothing is kept (media rate)
#
# THREADS is a real axis here and not a repeat: a cold single pass has far less
# memory-level parallelism than a cache-resident re-read, so 2 threads is
# latency-bound (measured pilot: s1 10.3 vs s0 8.3 GiB/s at 16 MiB, a 1.24x
# gap where the 16-thread saturation family reads 4.3x).  The socket asymmetry
# only opens up once enough cores are pulling.
#
# Sizes start at 2 MiB: below that one pass is short enough that the two phase
# barriers are a material share of the timed section, and the rate reads low.
# bw_run prints cold_pass_us in the notes and warns under 50 us/pass, so that
# gate is checkable per cell rather than assumed.
HDM_COLD_LADDER  = [s * MiB for s in (2, 4, 8, 16, 24, 32, 64, 128, 256)]
HDM_COLD_THREADS = [2, 8, 16]

# ---------------------------------------------------------------------------
# coldsat: THE SATURATION FAMILY, REDONE. Replaces HDM.sat, which is archived.
#
# HDM.sat swept THREADS at 256 MiB and called it media-bound because 256 MiB is
# 4x the LLC. It is not: this part's LLC replacement is scan-resistant, so a
# cyclic read stream keeps a resident subset (iMC witness 0.85 CAS/op at
# 256 MiB, 0.94 only by 768 MiB), and on the slow socket-1 HDM row that share
# was worth 3.7x. Its cacheable-WRITE cells were worse still: at 2 MiB the hot
# arm reads 471 GiB/s at 0.000 CAS/op - not one byte reached memory.
#
# Two changes fix it:
#   512 MiB  the hot s1->HDM row is flat from here (18.41 at 512 MiB, 18.37 at
#            768), so the ladder is past the point where more size buys less
#            cache. Node 2 has 1 GiB of 2 MiB hugetlb, so 512 MiB fits.
#   cold     every cell --cold-pass, so cache is not merely diluted but
#            excluded, verified per cell by the CAS witness.
#
# Arms, and what the timed pass contains for each (bw_host.h):
#   rd    one load pass.
#   wr    one store pass PLUS a CLFLUSHOPT+SFENCE of the same window, because a
#         cacheable store leaves the line dirty IN CACHE - without the
#         write-back inside the window the cell times an RFO and a store
#         buffer. Witness: cas_wr = 1.00/op.
#   wrnt  one store pass, NO trailing flush: a streaming store never allocated,
#         so there is nothing to write back and flushing only adds cost. This
#         arm did not need cold-pass at all (hot 88.21 vs cold 87.13 GiB/s,
#         same witness) and is run cold only so one instrument covers the whole
#         table.
#
# --imc rides the DRAM rows only. It is the location witness and it works there;
# an HDM row is behind CXL.mem, not behind this socket's memory controller, so
# its CAS counters would show ambient. It costs a matched IDLE window, which is
# why it is not on every row.
HDM_COLDSAT_SIZE    = 512 * MiB
HDM_COLDSAT_THREADS = [1, 2, 4, 8, 16, 24, 32]

# (label, --target).  dram:1 is the same-socket-as-the-device DRAM control;
# dram:0 is the far one.  Both are needed: from socket 0 the HDM read crosses
# UPI *and* CXL.mem, and only a remote-DRAM twin separates those two costs.
HDM_TARGETS = [("hdm", "hdm"), ("dram_s1", "dram:1"), ("dram_s0", "dram:0")]

# (label, --dir, --nt).  The cacheable write is an RFO + writeback; the NT
# write is a pure streaming store that never fetches the line.  They bound the
# write path from both sides, and the difference is the RFO traffic itself.
HDM_ARMS = [("rd", "rd", False), ("wr", "wr", False), ("wrnt", "wr", True)]

HDM_HOST_CASES = [
    _host("HDM.sat.s%d.%s.%s.t%d" % (sock, tlabel, alabel, nthr),
          target, sock, setup="none", dirn=dirn, nt=nt,
          threads=nthr, sizes=[HDM_SAT_SIZE], hot=True)
    for sock in (1, 0)
    for tlabel, target in HDM_TARGETS
    for alabel, dirn, nt in HDM_ARMS
    for nthr in HDM_SAT_THREADS
] + [
    # The Remote-SF knee.  Socket 0 is the corner under test (only the socket
    # REMOTE to the device caps); socket 1 is the negative control that must
    # stay flat, and dram:1 is the memory-type control - remote host DRAM is
    # not capped, so if BOTH fall at 18 MiB the effect is not the Remote SF.
    _host("HDM.knee.s%d.%s.rd" % (sock, tlabel),
          target, sock, setup="none", dirn="rd",
          threads=HOST_THREADS, sizes=HDM_KNEE_LADDER, hot=True)
    for sock in (0, 1)
    for tlabel, target in (("hdm", "hdm"), ("dram_s1", "dram:1"))
] + [
    _host("HDM.knee2.s%d.%s.rd" % (sock, tlabel),
          target, sock, setup="none", dirn="rd",
          threads=HDM_KNEE2_THREADS, sizes=HDM_KNEE2_LADDER, hot=True)
    for sock in (0, 1)
    for tlabel, target in (("hdm", "hdm"), ("dram_s1", "dram:1"))
] + [
    dict(_host("HDM.knee3.s%d.%s.rd" % (sock, tlabel),
               target, sock, setup="none", dirn="rd", hot=True,
               threads=HDM_KNEE2_THREADS, sizes=HDM_KNEE3_LADDER),
         hp="4K")   # exact 1 MiB steps - see the HDM_KNEE3_LADDER comment
    for sock in (0, 1)
    for tlabel, target in (("hdm", "hdm"), ("dram_s1", "dram:1"))
] + [
    dict(_host("HDM.knee4.s%d.%s.rd" % (sock, tlabel),
               target, sock, setup="none", dirn="rd", hot=True,
               threads=HDM_KNEE2_THREADS, sizes=HDM_KNEE4_LADDER),
         hp="4K")
    for sock in (0, 1)
    for tlabel, target in (("hdm", "hdm"), ("dram_s1", "dram:1"))
] + [
    dict(_host("HDM.knee5.s%d.%s.rd" % (sock, tlabel),
               target, sock, setup="none", dirn="rd", hot=True,
               threads=HDM_KNEE2_THREADS,
               sizes=list(reversed(HDM_KNEE4_LADDER))),
         hp="4K")
    for sock in (0, 1)
    for tlabel, target in (("hdm", "hdm"), ("dram_s1", "dram:1"))
] + [
    # The cold ladder — see HDM_COLD_LADDER.  Same four rows as the knee
    # family (both sockets x HDM and its remote-DRAM twin) so the two are
    # directly comparable point for point, and a thread axis on top.
    _host("HDM.cold.s%d.%s.rd.t%d" % (sock, tlabel, nthr),
          target, sock, setup="none", dirn="rd", cold_pass=True,
          threads=nthr, sizes=HDM_COLD_LADDER)
    for sock in (0, 1)
    for tlabel, target in (("hdm", "hdm"), ("dram_s1", "dram:1"))
    for nthr in HDM_COLD_THREADS
] + [
    # coldsat - see HDM_COLDSAT_SIZE. Same shape as the archived HDM.sat
    # (socket x target x arm x threads) so the two tables line up cell for
    # cell, but at a cache-free size and with every cell cold.
    _host("HDM.coldsat.s%d.%s.%s.t%d" % (sock, tlabel, alabel, nthr),
          target, sock, setup="none", dirn=dirn, nt=nt, cold_pass=True,
          imc=(tlabel != "hdm"), threads=nthr, sizes=[HDM_COLDSAT_SIZE])
    for sock in (1, 0)
    for tlabel, target in HDM_TARGETS
    for alabel, dirn, nt in HDM_ARMS
    for nthr in HDM_COLDSAT_THREADS
]
CASES += HDM_HOST_CASES

CASE_BY_NAME = {c["name"]: c for c in CASES}


def loops_for(ws_bytes: int, target_ops: int = None) -> int:
    lines = max(1, ws_bytes // 64)
    return max(1, min(MAX_LOOPS, (target_ops or TARGET_DEV_OPS) // lines))


def loops_ser_for(ws_bytes: int) -> int:
    """Passes for a serialized latency cell.  Small sets need many passes so
    the one unavoidable cold pass stops dominating the mean; big sets miss on
    every pass anyway, so the floor of 2 is enough."""
    lines = max(1, ws_bytes // 64)
    return max(MIN_SER_LOOPS, TARGET_SER_OPS // lines)


def hp_for(ws_bytes: int) -> str:
    """Hugepage size to request.

    bw_alloc rounds the request UP to the page size it actually uses, so a
    2 MiB hugepage would silently turn a 64 KiB knee point into a 2 MiB one and
    erase the knee.  Below 2 MiB, force 4 KiB pages and let bw_alloc merge
    whatever physically-adjacent runs the kernel gave us.
    """
    return "2M" if ws_bytes >= 2 * MiB else "4K"


def case_sizes(case, args) -> list:
    if case["kind"] == "host":
        sizes = list(case.get("sizes", [HOST_WS]))
    elif case.get("sizes"):
        # A corner case declares its own window because the window is part of
        # the corner DEFINITION, not a sweep axis: A1 at 1 MiB (core-resident)
        # and A1 at 8 MiB (a core/LLC mixture) are different corners, not two
        # points on one curve.  So --sizes must not silently redefine them.
        sizes = list(case["sizes"])
    elif args.sizes:
        sizes = list(args.sizes)
    elif case["ladder"] == "knee":
        sizes = list(KNEE_LADDER)
    elif case["ladder"] == "window":
        sizes = list(WINDOW_LADDER)
    else:
        sizes = list(STREAM_LADDER)
    if args.quick and len(sizes) > 2:
        sizes = [sizes[0], sizes[-1]]
    return sizes


def build_argv(case, ws_bytes, args, case_name=None, extra=None) -> list:
    """One bw_run invocation.  case_name overrides the CSV 'case' column so a
    companion run (trace / PMON) never lands in the headline series."""
    name = case_name or case["name"]
    argv = ["sudo", os.path.join(args.bin_dir, "bw_run"),
            "--bdf", args.bdf]
    argv += list(case["flags"])
    if case.get("ladder") == "window":
        # ws_bytes is the WALKED window; the allocation is pinned at
        # >= 2 MiB so it is hugetlb-backed and PA-contiguous at every point.
        # Sizing the allocation itself below 2 MiB forces 4 KiB pages, which
        # scatter the PA layout and turn the capacity knee into a conflict
        # ramp (dcoh_hit.md §5) - the exact trap --window-bytes exists for.
        alloc = max(WINDOW_MIN_ALLOC, int(ws_bytes))
        argv += ["--ws-bytes", str(alloc), "--window-bytes", str(int(ws_bytes)),
                 "--hp", "2M"]
    else:
        # A case may pin its page size ("hp"): the knee3 family forces 4K so
        # odd-MiB sizes stay exact instead of being rounded up to the next
        # 2 MiB hugepage by bw_alloc.
        argv += ["--ws-bytes", str(int(ws_bytes)),
                 "--hp", case.get("hp") or hp_for(ws_bytes)]
    if case["kind"] == "device":
        if case.get("serial"):
            argv += ["--loops", str(loops_ser_for(ws_bytes)), "--serialize",
                     "--max-times", str(DEV_MAX_TIMES), "--chain", args.chain]
        else:
            argv += ["--loops", str(loops_for(ws_bytes, case.get("target_ops"))),
                     "--max-times", str(DEV_MAX_TIMES),
                     "--chain", args.chain]
        # A source corner's headline row carries its own CAS witness.  The
        # replan's rule is that a bandwidth number without a location witness
        # may claim "measured X GiB/s" but never "path Y delivers X GiB/s" -
        # so the witness rides the headline cell, not only a companion.
        # --imc is perf_event_open reads taken before and after the stream; it
        # does no BAR polling, so it cannot perturb what it measures.
        if case.get("companions") in ("src", "srcurve") and "--imc" not in argv:
            argv += ["--imc"]
    else:
        # A host row may declare its own thread count: the HDM saturation
        # family sweeps THREADS as its axis (how many cores it takes to
        # saturate the path), which is a different question from the size
        # ladder every other family walks.
        duration = 1000 if args.quick else case.get("duration_ms",
                                                    HOST_DURATION_MS)
        argv += ["--threads", str(case.get("threads", HOST_THREADS)),
                 "--duration-ms", str(duration)]
    argv += list(extra or [])
    argv += ["--case", name,
             "--tag", cell_tag(name, ws_bytes),
             "--csv", args.csv_path]
    return argv


def _notes_measures(argv, value) -> list:
    """Rewrite the `measures=` key inside this cell's --notes.

    The steady-state and initial-state cells of one curve share a case (and so
    a --notes string), but they do NOT measure the same thing, and the analysis
    keys off this field.  Leaving a repeat cell labelled measures=steady would
    file the initial-state number under the steady-state name - the exact
    mislabelling --repeat-with-setup exists to prevent.
    """
    out = list(argv)
    for i, tok in enumerate(out):
        if tok == "--notes" and i + 1 < len(out):
            out[i + 1] = ";".join(
                ("measures=%s" % value) if p.startswith("measures=") else p
                for p in out[i + 1].split(";"))
            break
    return out


def cell_tag(case_name, ws_bytes) -> str:
    # Companion and repeat cells already carry their size in the case name
    # (they exist at several sizes under one case), so do not append it twice.
    suffix = "@%s" % fmt_size(ws_bytes)
    return case_name if case_name.endswith(suffix) else case_name + suffix


def sanitize(text) -> str:
    return "".join(c if (c.isalnum() or c in "._-") else "_" for c in str(text))


def utc_now_iso() -> str:
    return datetime.datetime.now(datetime.timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%SZ")


def plan_cells(cases, args) -> list:
    """Expand the case table into the ordered cell list.

    Companion runs come right after their headline cell so a device-cache warm
    state is still fresh, and so a wedge is attributed to the right case.
    """
    cells = []
    for case in cases:
        sizes = case_sizes(case, args)
        if getattr(args, "cold_curves", False):  # selftest passes a stub args
            # COLD mode.  The steady-state family measures what the stream
            # CONVERGES to — below the DCOH capacity an allocating stream is a
            # device-cache hit whatever the row is named (the source is touched
            # exactly once, on pass 1), so those curves characterise the DCOH,
            # not the source.  Here every ladder point instead runs as
            # R x (re-establish the source, stream ONE pass): the placement is
            # genuine at every point, and where the working set outgrows the
            # named structure the placement fails naturally — that failure IS
            # the knee this family exists to show.  Re-establishment evicts the
            # device's own copies by construction (host_dirty stores/RFO;
            # host_llc + shared CLFLUSH first, bw_host.c; `cold` issues the
            # DCOH Flush-Host ext-op), so no pass ever reads a stale DCOH hit.
            # Only the SRC curve rows carry setups that re-establish.
            if case.get("companions") != "srcurve":
                continue
            for ws in sizes:
                if args.sizes and ws not in args.sizes:
                    continue    # pick within the declared ladder, never add
                name = "%s.r@%s" % (case["name"], fmt_size(ws))
                # The warm-up matters: a cold package serves the first ~2.5 s
                # of holder snoop responses at a lower clock, and a bare
                # 12-rep cell measures that ramp instead of the corner
                # (343 vs the settled 376 Mops/s on SRC.s1_l2.RD_NC.r@1M).
                argv = build_argv(case, ws, args, case_name=name,
                                  extra=["--repeat-with-setup",
                                         str(SRC_REPEATS),
                                         "--repeat-warmup-ms",
                                         str(COLD_WARMUP_MS)])
                cells.append({"case": case, "name": name, "ws": ws,
                              "argv": _notes_measures(argv, "initial")})
            continue
        for ws in sizes:
            cells.append({"case": case, "name": case["name"], "ws": ws,
                          "argv": build_argv(case, ws, args)})
        if case["kind"] != "device" or not sizes:
            continue
        if case.get("companions") == "srcurve":
            # A source CURVE gets its companions at the three LANDMARK sizes,
            # not at the plateau point: the question a witness answers here is
            # "was the placement still genuine at this size", and that answer
            # changes across the knee, which is exactly where the landmarks sit.
            # Any landmark outside the row's own ladder is dropped rather than
            # silently added, so a companion can never sit at a size the curve
            # itself never measured.
            picked = [s for s in case.get("landmarks", []) if s in sizes]
            for grp in case.get("witness_groups", [3]):
                gname = "src" if grp == 3 else "src_clean"
                for ws in picked:
                    name = "%s#%s@%s" % (case["name"], gname, fmt_size(ws))
                    cells.append({"case": case, "name": name, "ws": ws,
                                  "argv": build_argv(case, ws, args,
                                                     case_name=name,
                                                     extra=["--pmon-group",
                                                            str(grp)])})
            # Initial-state spot cells.  bw_run refuses repeat+pmon (rebuilding
            # the state is itself host coherence traffic on the measured lines),
            # so these carry only the inline iMC witness.
            for ws in [s for s in case.get("repeat_sizes", []) if s in sizes]:
                name = "%s.r@%s" % (case["name"], fmt_size(ws))
                argv = build_argv(case, ws, args, case_name=name,
                                  extra=["--repeat-with-setup",
                                         str(SRC_REPEATS)])
                cells.append({"case": case, "name": name, "ws": ws,
                              "argv": _notes_measures(argv, "initial")})
            continue
        if case.get("companions") == "src":
            # Source corners get exactly one companion: the SRC PMON group,
            # which is the location witness (SF_E / SF_S / LLC_M / SNOOP_RESP).
            # They deliberately do NOT get the trace or the flow/occ/snoop
            # groups - those answer questions about the device pipeline, and
            # these corners are about where the HOST kept the line.
            #
            # --repeat-with-setup corners get NO companion at all: bw_run
            # refuses that combination, because re-establishing the state is
            # itself host coherence traffic on the measured lines and would be
            # counted as if it were the stream.
            if case.get("repeat"):
                continue
            name = case["name"] + "#src"
            cells.append({"case": case, "name": name, "ws": sizes[-1],
                          "argv": build_argv(case, sizes[-1], args,
                                             case_name=name,
                                             extra=["--pmon-group", "3"])})
            continue
        if not case.get("companions", True):
            continue
        big = sizes[-1]
        # Latency-under-load companion.  The trace drain thread eats BAR read
        # bandwidth, so it must NOT run on the headline bandwidth cell.
        if args.trace:
            name = case["name"] + "#trace"
            cells.append({"case": case, "name": name, "ws": big,
                          "argv": build_argv(case, big, args, case_name=name,
                                             extra=["--trace-window", "512"])})
        # PMON evidence companions: one group per invocation (only 4 CHA
        # counters exist per box), plateau point only.
        if args.pmon:
            for grp in (0, 1, 2):
                name = "%s#pmon%d" % (case["name"], grp)
                cells.append({"case": case, "name": name, "ws": big,
                              "argv": build_argv(case, big, args, case_name=name,
                                                 extra=["--pmon-group", str(grp),
                                                        "--imc"])})
    return cells


# ---------------------------------------------------------------------------
# Hardware-side helpers
# ---------------------------------------------------------------------------

HUGEPAGE_SYSFS = ("/sys/devices/system/node/node%d/hugepages/"
                  "hugepages-2048kB/nr_hugepages")


def reserve_hugepages(cells, nodes=(0, 1)) -> dict:
    """Raise nr_hugepages so the largest cell fits in 2 MiB hugetlb pages.

    Never lowers an existing reservation (another experiment may need it).  A
    failure here is not fatal: bw_alloc falls back to 4 KiB pages and merges
    physically-adjacent runs, which costs chunks, not correctness.
    """
    want_bytes = max([c["ws"] for c in cells], default=0)
    need = int(math.ceil(want_bytes / float(2 * MiB))) + 32   # +32 pages slack
    report = {}
    for node in nodes:
        path = HUGEPAGE_SYSFS % node
        entry = {"path": path, "need": need}
        try:
            with open(path) as f:
                cur = int(f.read().strip())
            entry["before"] = cur
            if cur < need:
                with open(path, "w") as f:
                    f.write(str(need))
                with open(path) as f:
                    entry["after"] = int(f.read().strip())
            else:
                entry["after"] = cur
            got = entry["after"]
            print("[bw_sweep] hugepages node%d: %d -> %d x 2MiB (need %d)%s"
                  % (node, cur, got, need,
                     "" if got >= need else "  WARNING: short, will fall back to 4K"))
        except OSError as exc:
            entry["error"] = str(exc)
            print("[bw_sweep] WARNING: cannot reserve hugepages on node%d (%s); "
                  "bw_run will fall back to 4 KiB pages" % (node, exc))
        report["node%d" % node] = entry
    return report


# Binaries that drive the traffic generator, the CLST monitor, or the uncore
# PMON.  All three are singleton resources on this box: there is ONE TGEN task
# FSM, the CLST counters are static globals, and the uncore PMON has a global
# freeze bit.  Two processes using any of them corrupt both runs, and
# interleaved TGEN register writes can wedge the DCOH badly enough to need a
# power cycle.
EXCLUSIVE_BINARIES = (
    "bw_run", "cacheline_state_latency", "coh_runner", "tgen_test",
    "clst_monitor", "cha_monitor", "cha_hash_probe", "dcoh_dir_probe",
    "hdm_xsocket_snoop", "hdm_pingpong_perf", "tgen_run",
)


def find_conflicting_processes(exclude_pid=None):
    """Return [(pid, cmd)] for other live processes driving the shared hardware.

    THIS CHECK EXISTS BECAUSE THE COST OF SKIPPING IT IS A POWER CYCLE.  On
    2026-08-08 a bandwidth cell and a cacheline_state_latency baseline ran
    concurrently against the same BDF; their TGEN register writes interleaved,
    the FSM was left in DONE with no readable status, and DEVICE_READY stayed 0
    through the entire soft-reset -> CXL-reset -> PCIe-reset -> remove/rescan
    ladder.  Both runs were lost.  A three-second scan up front is cheap.
    """
    out = []
    try:
        ps = subprocess.run(["ps", "-eo", "pid=,comm=,args="],
                            stdout=subprocess.PIPE, text=True, timeout=20)
    except (OSError, subprocess.TimeoutExpired):
        return out            # cannot tell; caller decides what to do

    # Match on COMM - the kernel's own name for the running executable - not on
    # the command line.  Scanning the argv string is ambiguous in both
    # directions: `tail -f .../bw_run.log`, `vim .../bw_run.c` and
    # `grep bw_run script.sh` all contain the token while running nothing, and
    # a spurious abort here is worse than no guard at all, because the obvious
    # workaround is --force-shared.  comm is truncated to 15 characters
    # (TASK_COMM_LEN-1), so compare against the truncated name; wrappers such
    # as `timeout`/`sudo` need no special case, since the real child is its own
    # process and gets scanned on its own.
    want = {b[:15]: b for b in EXCLUSIVE_BINARIES}
    me = os.getpid() if exclude_pid is None else exclude_pid
    for line in (ps.stdout or "").splitlines():
        parts = line.split(None, 2)
        if len(parts) < 2:
            continue
        try:
            pid = int(parts[0])
        except ValueError:
            continue
        if pid == me or pid == os.getpid():
            continue
        if parts[1] in want:
            out.append((pid, (parts[2] if len(parts) > 2 else parts[1])[:160]))
    return out


def preflight_exclusive(force=False) -> bool:
    """Refuse to start while another process is driving the shared hardware."""
    clash = find_conflicting_processes()
    if not clash:
        return True
    print("[bw_sweep] ANOTHER PROCESS IS USING THE SHARED HARDWARE:")
    for pid, cmd in clash:
        print("[bw_sweep]   pid %-8d %s" % (pid, cmd))
    if force:
        print("[bw_sweep] --force-shared given; continuing anyway. Expect both "
              "runs to be corrupted and the device to need a power cycle.")
        return True
    print("[bw_sweep] REFUSING TO START. There is one TGEN task FSM, one set of\n"
          "           CLST counters and one uncore PMON freeze bit on this box;\n"
          "           two users of any of them corrupt both runs and can wedge\n"
          "           the DCOH until a power cycle. Wait for the other run, or\n"
          "           pass --force-shared if you are certain it is harmless.")
    return False


def enable_bar(bdf) -> bool:
    """Set Memory-Space + Bus-Master.  Without this every MMIO silently fails."""
    cmd = ["sudo", "setpci", "-s", bdf, "COMMAND=0x006"]
    try:
        proc = subprocess.run(cmd, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, timeout=30)
        if proc.returncode != 0:
            print("[bw_sweep] WARNING: %s -> rc=%d %s"
                  % (" ".join(cmd), proc.returncode, (proc.stdout or "").strip()))
        return proc.returncode == 0
    except (OSError, subprocess.TimeoutExpired) as exc:
        print("[bw_sweep] WARNING: setpci failed: %s" % exc)
        return False


def reset_ladder(args) -> None:
    """tgen soft/CXL/PCIe reset, then re-arm the BAR.

    Order matters: a PCIe reset clears the COMMAND register, so the setpci
    MUST come after the reset, not before.
    """
    cmd = ["sudo", os.path.join(args.bin_dir, "tgen_test"), args.bdf, "--reset-only"]
    print("[bw_sweep] reset: %s" % " ".join(shlex.quote(c) for c in cmd))
    try:
        subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, timeout=120)
    except (OSError, subprocess.TimeoutExpired) as exc:
        print("[bw_sweep] reset raised %s (continuing)" % exc)
    enable_bar(args.bdf)
    time.sleep(2)


def _kill_group(proc, who, timeout_s):
    """SIGTERM the child's process group, then SIGKILL if it will not go.

    Shared by the sweeper and the contention wrapper.  The grace period is what
    makes this safe rather than merely thorough: bw_run's signal-free design
    means SIGTERM ends it at a well-defined point, and the traffic generator
    gets a chance to finish the task it is waiting on instead of being
    abandoned mid-transaction.
    """
    note = "\n(%s: timed out after %d s; signalling the process group)\n" % (who, timeout_s)
    try:
        pgid = os.getpgid(proc.pid)
    except OSError:
        pgid = None
    if pgid is not None:
        try:
            os.killpg(pgid, signal.SIGTERM)
        except OSError:
            pass
    try:
        out = proc.communicate(timeout=30)[0] or ""
    except subprocess.TimeoutExpired:
        if pgid is not None:
            try:
                os.killpg(pgid, signal.SIGKILL)
            except OSError:
                pass
        note += "(%s: SIGTERM ignored, escalated to SIGKILL)\n" % who
        try:
            out = proc.communicate(timeout=30)[0] or ""
        except subprocess.TimeoutExpired:
            out = ""
            note += "(%s: process group STILL alive after SIGKILL)\n" % who
    return (out or "") + note


def run_cell(argv, log_path):
    """Run one bw_run.  Returns (rc, elapsed_s, timed_out).

    On timeout the whole PROCESS GROUP is signalled, not just the direct child.
    argv[0] is `sudo`, which forks; killing only the child leaves the real
    bw_run orphaned and STILL DRIVING THE TGEN, and the sweeper's very next
    action on a timeout is to run the reset ladder.  Resetting the generator
    underneath a live driver is precisely the two-driver race that wedged this
    device on 2026-08-08 and cost a power cycle.  SIGTERM first, with a grace
    period, so bw_run can finish acking its outstanding task before it dies.
    """
    started = time.time()
    timed_out = False
    try:
        proc = subprocess.Popen(argv, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True,
                                start_new_session=True)
    except OSError as exc:
        with open(log_path, "a") as f:
            f.write("bw_sweep: cannot exec: %s\n" % exc)
        return -2, time.time() - started, False
    try:
        out = proc.communicate(timeout=CELL_TIMEOUT_S)[0] or ""
        rc = proc.returncode
    except subprocess.TimeoutExpired:
        rc, timed_out = -1, True
        out = _kill_group(proc, "bw_sweep", CELL_TIMEOUT_S)
    elapsed = time.time() - started
    with open(log_path, "a") as f:
        f.write("$ %s\n" % " ".join(shlex.quote(a) for a in argv))
        f.write(out)
        f.write("\n[bw_sweep] rc=%d elapsed=%.1fs\n\n" % (rc, elapsed))
    return rc, elapsed, timed_out


# ---------------------------------------------------------------------------
# Selftest - no root, no hardware
# ---------------------------------------------------------------------------

GOLDEN_CSV = (
    ",".join(BW_CSV_COLUMNS) + "\n"
    "device.RD_NC.host_dram.cold_stream,s1->dram_s1,nc,cold,"
    "32768,4096,262144,0.001234,262144,262144,212.5,212.5,12.97,"
    ",,,"                       # p50/p95/p99 not measured
    "1024.5,,,,,,,"             # tor_inserts only; rest of this group empty
    "-1,,,"                     # clst_h2d = -1 (not run), hdm_ar/hdm_aw empty
    '"duty=0.99;mops_wall=280.1;ntasks=4;err=0"\n'
)


def _argv_kv(argv) -> dict:
    """{flag: value} for a generated bw_run argv.

    Skips argv[0:2] (sudo + the binary) and treats a token followed by another
    "--" token as a boolean flag, so callers test those with `in argv`.
    """
    return {argv[i]: argv[i + 1] for i in range(2, len(argv) - 1)
            if argv[i].startswith("--") and not argv[i + 1].startswith("--")}


def _selftest_argv(results):
    """(a) every case expands to argv using only real bw_run flags."""
    args = argparse.Namespace(
        bdf=DEFAULT_BDF, bin_dir="bin", csv_path="log/x/bw.csv",
        sizes=None, quick=False, chain="queued", trace=True, pmon=True)
    cells = plan_cells(CASES, args)
    ok, msgs = True, []
    if not cells:
        return results.append(("argv expansion", False, "no cells planned"))
    for cell in cells:
        argv = cell["argv"]
        if argv[0] != "sudo" or not argv[1].endswith("bw_run"):
            ok = False
            msgs.append("%s: argv does not start with sudo .../bw_run" % cell["name"])
            continue
        i = 2
        while i < len(argv):
            tok = argv[i]
            if not tok.startswith("--"):
                ok = False
                msgs.append("%s: stray positional %r" % (cell["name"], tok))
                i += 1
                continue
            if tok in BW_RUN_BOOL_FLAGS:
                i += 1
            elif tok in BW_RUN_VALUE_FLAGS:
                if i + 1 >= len(argv) or argv[i + 1].startswith("--"):
                    ok = False
                    msgs.append("%s: %s has no value" % (cell["name"], tok))
                i += 2
            else:
                ok = False
                msgs.append("%s: unknown flag %s" % (cell["name"], tok))
                i += 1
    detail = "%d cells expanded" % len(cells)
    if msgs:
        detail = "; ".join(msgs[:6])
    results.append(("argv expansion", ok, detail))


def _selftest_csv(results):
    """(b) the CSV parser survives empty numeric fields + a quoted notes cell."""
    rows = parse_bw_csv(io.StringIO(GOLDEN_CSV))
    checks = [
        ("row count", len(rows) == 1),
    ]
    if rows:
        r = rows[0]
        checks += [
            ("case text", r["case"] == "device.RD_NC.host_dram.cold_stream"),
            ("complete_mops float", r["complete_mops"] == 212.5),
            ("working_set_bytes float", r["working_set_bytes"] == 262144.0),
            ("empty p50 -> None", r["p50_issue_complete_ns"] is None),
            ("empty sf_lookup -> None", r["sf_lookup"] is None),
            ("empty upi_traffic -> None", r["upi_traffic"] is None),
            ("measured counter kept", r["cha_tor_inserts"] == 1024.5),
            ("sentinel clst_h2d kept", r["clst_h2d"] == -1.0),
            ("notes quoted intact",
             r["notes"] == "duty=0.99;mops_wall=280.1;ntasks=4;err=0"),
            ("notes parsed", r["notes_kv"].get("duty") == "0.99"
             and r["notes_kv"].get("err") == "0"),
        ]
    # Header-only and totally empty input must both yield zero rows, not raise.
    checks.append(("header-only ok",
                   parse_bw_csv(io.StringIO(",".join(BW_CSV_COLUMNS) + "\n")) == []))
    checks.append(("empty input ok", parse_bw_csv(io.StringIO("")) == []))
    bad = [n for n, good in checks if not good]
    results.append(("csv parser", not bad,
                    "all %d sub-checks pass" % len(checks) if not bad
                    else "failed: " + ", ".join(bad)))


def _selftest_sizes(results):
    """(c) the size-suffix parser."""
    cases = [("256K", 262144), ("1M", 1048576), ("2MiB", 2097152),
             ("64M", 67108864), ("1G", 1073741824), ("4096", 4096),
             (" 8m ", 8 * MiB), ("512k", 512 * KiB)]
    bad = []
    for text, want in cases:
        try:
            got = parse_size(text)
        except ValueError as exc:
            bad.append("%r raised %s" % (text, exc))
            continue
        if got != want:
            bad.append("%r -> %d, want %d" % (text, got, want))
    for text in ("", "M", "abc", "-1M", "0"):
        try:
            parse_size(text)
            bad.append("%r should have raised" % text)
        except ValueError:
            pass
    round_trip = [n for n in (64 * KiB, 256 * KiB, 8 * MiB, 256 * MiB, 1 * GiB)
                  if parse_size(fmt_size(n)) != n]
    if round_trip:
        bad.append("fmt_size round-trip broken for %r" % round_trip)
    results.append(("size parser", not bad,
                    "%d cases pass" % len(cases) if not bad else "; ".join(bad)))


def _selftest_window(results):
    """(d) window cells: allocation pinned >= 2 MiB, window == ladder size,
    hugepages forced, no companions, open loop (no --serialize)."""
    args = argparse.Namespace(
        bdf=DEFAULT_BDF, bin_dir="bin", csv_path="log/x/bw.csv",
        sizes=None, quick=False, chain="queued", trace=True, pmon=True)
    cells = [c for c in plan_cells(CASES, args)
             if ".window_stream" in c["name"]]
    bad = []
    # Only the LADDER window cases expand over WINDOW_LADDER.  The targeted
    # source corners share the window mechanism but declare their own single
    # window, so they are excluded from this count.
    want = len([c for c in CASES
                if c.get("ladder") == "window" and not c.get("sizes")]) \
        * len(WINDOW_LADDER)
    if len(cells) != want:
        bad.append("expected %d window cells, planned %d" % (want, len(cells)))
    for cell in cells:
        argv = cell["argv"]
        kv = _argv_kv(argv)
        ws = int(kv.get("--ws-bytes", -1))
        win = int(kv.get("--window-bytes", -1))
        if "#" in cell["name"]:
            bad.append("%s: window case grew a companion" % cell["name"])
        if win != cell["ws"]:
            bad.append("%s: --window-bytes %d != ladder %d"
                       % (cell["name"], win, cell["ws"]))
        if ws != max(WINDOW_MIN_ALLOC, cell["ws"]):
            bad.append("%s: allocation %d not pinned to >= 2 MiB"
                       % (cell["name"], ws))
        if kv.get("--hp") != "2M":
            bad.append("%s: --hp %s, want 2M" % (cell["name"], kv.get("--hp")))
        if "--serialize" in argv:
            bad.append("%s: window cell must be open loop" % cell["name"])
    results.append(("window cells", not bad,
                    "%d cells checked" % len(cells) if not bad
                    else "; ".join(bad[:6])))


def _selftest_src(results):
    """(e) the targeted-pressure corners.

    These checks encode the measurement premises, not just the syntax.  Each
    one corresponds to a way the corner could silently stop measuring what its
    name says while still producing a plausible number.
    """
    args = argparse.Namespace(
        bdf=DEFAULT_BDF, bin_dir="bin", csv_path="log/x/bw.csv",
        sizes=[2 * MiB], quick=False, chain="queued", trace=True, pmon=True)
    cells = [c for c in plan_cells(SRC_CASES, args)]
    bad = []
    by_name = {c["name"]: c for c in cells}

    kv = _argv_kv

    for c in cells:
        k, name = kv(c["argv"]), c["name"]
        # A declared corner window must survive --sizes: the window is part of
        # the corner definition (1 MiB is core-resident, 8 MiB is not).
        if int(k.get("--window-bytes", -1)) != c["ws"]:
            bad.append("%s: window %s != declared %d"
                       % (name, k.get("--window-bytes"), c["ws"]))
        # Allocation must stay >= 2 MiB or the allocator drops to 4 KiB pages
        # and the PA scatters, which changes the device-cache geometry.
        if int(k.get("--ws-bytes", -1)) < WINDOW_MIN_ALLOC:
            bad.append("%s: allocation %s below 2 MiB" % (name, k.get("--ws-bytes")))
        # Every headline corner must carry its CAS location witness.
        if "#" not in name and "--imc" not in c["argv"]:
            bad.append("%s: headline corner has no --imc witness" % name)
        # bw_run refuses repeat+pmon; the planner must never build it.
        if "--repeat-with-setup" in k and "--pmon-group" in k:
            bad.append("%s: repeat-with-setup combined with pmon" % name)

    # Both rulers on every STEADY-STATE read corner (replan §2-P2).
    #
    # The "...r" repeat variants are deliberately single-ruler, and that is a
    # measurement fact rather than an omission: --repeat-with-setup exists to
    # recover the INITIAL state of a corner the stream consumes, and `nc` on a
    # DRAM-homed line does not consume its source (an M holder stays M,
    # settled).  For nc the steady state IS the initial state, so a repeat
    # variant would re-measure the same thing at 12x the cost.
    read_stems = set()
    for c in cells:
        n = c["name"]
        if "#" in n or "CXL_R-" not in n:
            continue
        if c["case"].get("repeat"):
            continue
        read_stems.add(n.rsplit("-", 1)[0])
    for stem in sorted(read_stems):
        for hint in ("nc", "shared"):
            if "%s-%s" % (stem, hint) not in by_name:
                bad.append("%s: missing the %s ruler" % (stem, hint))

    # The A2 lever must actually vary k while holding the working set fixed -
    # if the window moved with k, the "lever" would be a capacity sweep.
    a2 = [c for c in cells if c["name"].startswith("A2.") and "#" not in c["name"]]
    if len({c["ws"] for c in a2}) != 1:
        bad.append("A2 lever: working set is not constant across k")
    ks = set()
    for c in a2:
        s = kv(c["argv"]).get("--setup", "")
        ks.add(s.split(":")[1] if s.count(":") >= 2 else "?")
    if ks != {"2", "4", "8"}:
        bad.append("A2 lever: k values are %s, want 2/4/8" % sorted(ks))

    # The k-forms declare k AND list cpus; a mismatch would silently run a
    # different k than the corner name claims, so bw_run rejects it - the
    # planner must not generate one.
    kforms = ("host_dirty_shard:", "host_dirty_split:", "host_llc_split:")
    for c in cells:
        s = kv(c["argv"]).get("--setup", "")
        if s.startswith(kforms):
            _, kstr, cpus = s.split(":", 2)
            if len(cpus.split(",")) != int(kstr):
                bad.append("%s: k=%s but %d cpus"
                           % (c["name"], kstr, len(cpus.split(","))))
        if s.startswith(kforms) or s.startswith("host_shared_multi:"):
            cl = s.rsplit(":", 1)[1].split(",")
            if len(set(cl)) != len(cl):
                bad.append("%s: duplicate cpu in %s" % (c["name"], s))

    results.append(("src corners", not bad,
                    "%d cells checked" % len(cells) if not bad
                    else "; ".join(bad[:8])))


def _selftest_srcurve(results):
    """(f) the source-located curves.

    Every check here is a way a curve could keep producing plausible numbers
    while no longer measuring the source in its own name.
    """
    args = argparse.Namespace(
        bdf=DEFAULT_BDF, bin_dir="bin", csv_path="log/x/bw.csv",
        sizes=[2 * MiB], quick=False, chain="queued", trace=True, pmon=True)
    cells = plan_cells(SRC_CURVE_CASES, args)
    bad = []

    kv = _argv_kv

    # 8 sources x 3 ops, and every one of them a real curve rather than a point.
    if len(SRC_CURVE_CASES) != len(SRC_ROWS) * len(SRC_CURVE_OPS):
        bad.append("expected %d curves, built %d"
                   % (len(SRC_ROWS) * len(SRC_CURVE_OPS), len(SRC_CURVE_CASES)))
    for c in SRC_CURVE_CASES:
        if len(c["sizes"]) < len(WINDOW_LADDER):
            bad.append("%s: %d ladder points, want >= %d"
                       % (c["name"], len(c["sizes"]), len(WINDOW_LADDER)))
        # A declared ladder must survive --sizes; the window IS the axis here.
        if sorted(set(c["sizes"])) != c["sizes"]:
            bad.append("%s: ladder not sorted/deduped" % c["name"])

    for c in cells:
        k, name = kv(c["argv"]), c["name"]
        if int(k.get("--window-bytes", -1)) != c["ws"]:
            bad.append("%s: window %s != planned %d"
                       % (name, k.get("--window-bytes"), c["ws"]))
        # Below 2 MiB the allocator drops to 4 KiB pages and the PA scatters,
        # which turns a capacity knee into a conflict ramp.
        if int(k.get("--ws-bytes", -1)) < WINDOW_MIN_ALLOC:
            bad.append("%s: allocation %s below 2 MiB" % (name, k.get("--ws-bytes")))
        if "--imc" not in c["argv"]:
            bad.append("%s: no inline CAS witness" % name)
        if "--repeat-with-setup" in k and "--pmon-group" in k:
            bad.append("%s: repeat combined with pmon (bw_run refuses)" % name)
        # measures= must match what the cell actually does, or the initial-state
        # number gets filed under the steady-state name.
        want = "initial" if "--repeat-with-setup" in k else "steady"
        if ("measures=%s" % want) not in k.get("--notes", ""):
            bad.append("%s: notes claim %s" % (name, k.get("--notes")))
        # The HDM row is the only one allowed to set target_hdm, and it must
        # carry the bw_run-side gate too.
        is_hdm = k.get("--target") == "hdm"
        if is_hdm != ("--allow-device-hdm" in c["argv"]):
            bad.append("%s: HDM gate does not match --target" % name)

    # Witness companions must sit ON the curve's own ladder, or they describe a
    # size the curve never measured.
    for c in cells:
        if "#" not in c["name"]:
            continue
        if c["ws"] not in c["case"]["sizes"]:
            bad.append("%s: companion size not on the ladder" % c["name"])

    # The clean-LLC rows need the clean witness group: `src` watches SF_E/SF_S/
    # LLC_M, all of which read ~0 for a CLDEMOTE-placed clean line.
    for c in SRC_CURVE_CASES:
        if c["src_row"] in SRC_CLEAN_ROWS and 4 not in c["witness_groups"]:
            bad.append("%s: clean-LLC row without the src_clean group" % c["name"])

    # The HDM row must not be reachable without the explicit gate.
    if any(c.get("gated_hdm") for c in select_cases("SRC.", allow_device_hdm=False)):
        bad.append("HDM row survives select_cases without --allow-device-hdm")
    if not any(c.get("gated_hdm")
               for c in select_cases("SRC.", allow_device_hdm=True)):
        bad.append("HDM row missing even with --allow-device-hdm")

    results.append(("source curves", not bad,
                    "%d cells over %d curves" % (len(cells), len(SRC_CURVE_CASES))
                    if not bad else "; ".join(bad[:8])))


def _selftest_hdm(results):
    """The HDM host family (plan corners H-LS / H-RS).

    The load-bearing check is the BAR one.  Every row here is a host actor
    that must never open the FPGA BAR, because the whole point of the family
    is that it can run beside a device actor.  A row that silently picked up
    bw_run's default setup (`cold`) WOULD open it, and the failure mode is a
    wedged DCOH rather than a wrong number - so it is asserted, not assumed.
    """
    bad = []
    stub = argparse.Namespace(bin_dir="bin", bdf=DEFAULT_BDF, quick=False,
                              sizes=None, chain="queued",
                              csv_path="/tmp/hdm.csv", cold_curves=False)
    cells = 0
    for c in HDM_HOST_CASES:
        name = c["name"]
        if c["kind"] != "host":
            bad.append("%s: not a host case" % name)
            continue
        for ws in case_sizes(c, stub):
            cells += 1
            argv = build_argv(c, ws, stub)
            k = _argv_kv(argv)
            if k.get("--actor") != "host":
                bad.append("%s: --actor %s" % (name, k.get("--actor")))
            # THE safety assertion: BAR-free.
            if k.get("--setup") != "none":
                bad.append("%s: --setup %s, want none (BAR-free)"
                           % (name, k.get("--setup")))
            if "--allow-device-hdm" in argv or c.get("gated_hdm"):
                bad.append("%s: host row carries the device-HDM gate" % name)
            for tok in ("--loops", "--serialize", "--hint", "--max-times"):
                if tok in argv:
                    bad.append("%s: device-only flag %s" % (name, tok))
            # name <-> flags agreement, field by field.
            parts = name.split(".")
            sock = parts[2]
            if k.get("--op-socket") != sock[1:]:
                bad.append("%s: --op-socket %s" % (name, k.get("--op-socket")))
            tlabel = parts[3]
            want_t = dict(HDM_TARGETS)[tlabel]
            if k.get("--target") != want_t:
                bad.append("%s: --target %s, want %s"
                           % (name, k.get("--target"), want_t))
            alabel = parts[4]
            want_dir, want_nt = {a[0]: (a[1], a[2]) for a in HDM_ARMS}[alabel]
            if k.get("--dir") != want_dir:
                bad.append("%s: --dir %s, want %s" % (name, k.get("--dir"),
                                                      want_dir))
            if (("--nt" in argv) != want_nt):
                bad.append("%s: --nt %s, want %s"
                           % (name, "--nt" in argv, want_nt))
            if parts[1] == "sat":
                if k.get("--threads") != parts[5][1:]:
                    bad.append("%s: --threads %s" % (name, k.get("--threads")))
                if int(k.get("--ws-bytes", 0)) != HDM_SAT_SIZE:
                    bad.append("%s: sat size %s" % (name, k.get("--ws-bytes")))

    # Every HDM measurement needs its same-socket DRAM twins, or the number is
    # a bare GiB/s with nothing to divide the host plumbing out against.
    names = {c["name"] for c in HDM_HOST_CASES}
    for c in HDM_HOST_CASES:
        p = c["name"].split(".")
        if p[3] != "hdm":
            continue
        wants = (["dram_s1", "dram_s0"] if p[1] == "sat" else ["dram_s1"])
        for tw in wants:
            twin = ".".join(p[:3] + [tw] + p[4:])
            if twin not in names:
                bad.append("%s: missing control twin %s" % (c["name"], twin))

    if sorted(set(HDM_KNEE_LADDER)) != list(HDM_KNEE_LADDER):
        bad.append("knee ladder not sorted/deduped")
    if 18 * MiB not in HDM_KNEE_LADDER:
        bad.append("knee ladder misses the ~18 MiB Remote-SF cap")
    # The cap is socket-asymmetric, so socket 1 is the control that must exist.
    if not any(c["name"].startswith("HDM.knee.s1.hdm") for c in HDM_HOST_CASES):
        bad.append("knee family has no socket-1 negative control")

    for lad in (HDM_KNEE2_LADDER, HDM_KNEE3_LADDER):
        if sorted(set(lad)) != list(lad):
            bad.append("a knee ladder is not sorted/deduped")
    # knee3 must actually deliver the 1 MiB resolution it exists for, on 4 KiB
    # pages (2 MiB hugetlb would round the odd sizes onto their even
    # neighbors and silently halve it).
    for m in (3, 5, 7, 13, 15, 17, 19):
        if m * MiB not in HDM_KNEE3_LADDER:
            bad.append("knee3 ladder misses the %d MiB fine step" % m)
    for c in HDM_HOST_CASES:
        if (".knee3." in c["name"] or ".knee4." in c["name"]
                or ".knee5." in c["name"]) and c.get("hp") != "4K":
            bad.append("%s: fine ladder without hp=4K" % c["name"])
    # knee4 must resolve the cap to one 512 KiB step, or it does not answer
    # the question it was added for.
    steps = {HDM_KNEE4_LADDER[i + 1] - HDM_KNEE4_LADDER[i]
             for i in range(len(HDM_KNEE4_LADDER) - 1)}
    if steps != {512 * KiB}:
        bad.append("knee4 ladder is not a uniform 512 KiB step: %s" % steps)
    if HDM_KNEE4_LADDER[0] > 8 * MiB or HDM_KNEE4_LADDER[-1] < 13 * MiB:
        bad.append("knee4 ladder does not span 8-13 MiB")
    k5 = [c for c in HDM_HOST_CASES if ".knee5." in c["name"]]
    if not k5 or any(c["sizes"] != list(reversed(HDM_KNEE4_LADDER)) for c in k5):
        bad.append("knee5 is not knee4 reversed (the order control)")

    # cold: the flag IS the family.  A cold case without --cold-pass silently
    # becomes another hot ladder under a name that promises media reads, and a
    # knee case that grew the flag stops measuring residency - so both
    # directions are checked, not just one.
    cold = [c for c in HDM_HOST_CASES if ".cold." in c["name"]]
    if not cold:
        bad.append("cold family is missing")
    for c in HDM_HOST_CASES:
        has = "--cold-pass" in c["flags"]
        if (".cold." in c["name"] or ".coldsat." in c["name"]) != has:
            bad.append("%s: --cold-pass %s" % (c["name"], "unexpected" if has
                                               else "missing"))
    if sorted(set(HDM_COLD_LADDER)) != list(HDM_COLD_LADDER):
        bad.append("cold ladder not sorted/deduped")
    # Below 2 MiB one pass is short enough that the phase barriers dominate the
    # timed section and the rate reads low; that is a property of the
    # instrument, so it is enforced here rather than caught in the data.
    if HDM_COLD_LADDER[0] < 2 * MiB:
        bad.append("cold ladder starts below the 2 MiB barrier-overhead floor")
    # The ladder has to reach the size the SATURATION family already measured,
    # or the cold curve has no independently-known point to land on.
    if HDM_SAT_SIZE not in HDM_COLD_LADDER:
        bad.append("cold ladder never reaches the saturation size %d"
                   % HDM_SAT_SIZE)
    if any(c["sizes"] != HDM_COLD_LADDER for c in cold):
        bad.append("a cold row walks a different ladder")

    # coldsat replaces sat: same shape, cache-free size, every cell cold. If
    # they ever stop matching cell for cell the two tables can no longer be
    # read against each other, which is the whole point of keeping the shape.
    cs = [c for c in HDM_HOST_CASES if ".coldsat." in c["name"]]
    if len(cs) != len(HDM_TARGETS) * len(HDM_ARMS) * len(HDM_COLDSAT_THREADS) * 2:
        bad.append("coldsat is not the same shape as the sat family")
    if any(c["sizes"] != [HDM_COLDSAT_SIZE] for c in cs):
        bad.append("a coldsat row is not at HDM_COLDSAT_SIZE")
    if HDM_COLDSAT_SIZE <= HDM_SAT_SIZE:
        bad.append("coldsat size is not past the sat size it corrects")
    # --imc is the LOCATION witness and it only works on a host-DRAM target.
    for c in cs:
        want = ".hdm." not in c["name"]
        if ("--imc" in c["flags"]) != want:
            bad.append("%s: --imc %s" % (c["name"],
                                         "on an HDM row" if not want else "missing"))
    # Every hot family must be FLAGGED hot, every cold one must not be. A hot
    # row that escapes the gate runs by default and reports cache residency
    # under a target's name, which is the exact confusion the flag exists for.
    for c in HDM_HOST_CASES:
        fam = c["name"].split(".")[1]
        is_hot = fam in ("sat", "knee", "knee2", "knee3", "knee4", "knee5")
        if bool(c.get("hot")) != is_hot:
            bad.append("%s: hot=%s" % (c["name"], c.get("hot")))
        if is_hot and "--cold-pass" in c["flags"]:
            bad.append("%s: hot family carries --cold-pass" % c["name"])
        if not is_hot and c.get("hot"):
            bad.append("%s: cold family flagged hot" % c["name"])

    want_cells = (len(HDM_TARGETS) * len(HDM_ARMS) * len(HDM_SAT_THREADS) * 2
                  + len(HDM_KNEE_LADDER) * 4
                  + len(HDM_KNEE2_LADDER) * 4
                  + len(HDM_KNEE3_LADDER) * 4
                  + len(HDM_KNEE4_LADDER) * 8    # knee4 + knee5
                  + len(HDM_COLD_LADDER) * 4 * len(HDM_COLD_THREADS)
                  + len(HDM_TARGETS) * len(HDM_ARMS)
                    * len(HDM_COLDSAT_THREADS) * 2)
    if cells != want_cells:
        bad.append("planned %d cells, want %d" % (cells, want_cells))

    results.append(("hdm host", not bad,
                    "%d cells over %d rows" % (cells, len(HDM_HOST_CASES))
                    if not bad else "; ".join(bad[:8])))


def do_selftest() -> int:
    results = []
    _selftest_argv(results)
    _selftest_csv(results)
    _selftest_sizes(results)
    _selftest_window(results)
    _selftest_src(results)
    _selftest_srcurve(results)
    _selftest_hdm(results)
    failed = 0
    for name, ok, detail in results:
        print("[%s] %-16s %s" % ("PASS" if ok else "FAIL", name, detail))
        failed += 0 if ok else 1
    print("[bw_sweep] selftest: %d/%d checks passed"
          % (len(results) - failed, len(results)))
    return 1 if failed else 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def select_cases(spec, phase=None, allow_device_hdm=False,
                 include_hot=False):
    """Pick cases by name/substring, then apply the phase and HDM gates.

    The HDM gate is not a convenience filter.  A device request at an HDM PA
    needs target_hdm=1, and getting that bit wrong wedges the DCOH MSHR until
    the machine is power-cycled, so the row must never be reachable by a plain
    `--cases SRC.` or a bare full-sweep run.  bw_run refuses it a second time on
    its own; this is the outer of the two gates.
    """
    if not spec:
        picked = list(CASES)
    else:
        picked = _select_by_spec(spec)
    if phase:
        want = {p.strip().upper() for p in phase.split(",") if p.strip()}
        picked = [c for c in picked if c.get("phase") in want]
    if not include_hot:
        warm = [c for c in picked if c.get("hot")]
        if warm:
            print("[bw_sweep] skipping %d HOT case(s). COLD IS THE DEFAULT: a hot "
                  "cell re-reads a cache-resident window, so it measures host "
                  "cache RESIDENCY, not the named target (hdm_access.md §5). "
                  "Pass --include-hot to run them anyway:\n"
                  "           %s%s"
                  % (len(warm), ", ".join(c["name"] for c in warm[:6]),
                     " ..." if len(warm) > 6 else ""))
        picked = [c for c in picked if not c.get("hot")]
    if not allow_device_hdm:
        dropped = [c for c in picked if c.get("gated_hdm")]
        if dropped:
            print("[bw_sweep] skipping %d HDM device case(s) — pass "
                  "--allow-device-hdm (operator present) to include them:\n"
                  "           %s" % (len(dropped),
                                     ", ".join(c["name"] for c in dropped)))
        picked = [c for c in picked if not c.get("gated_hdm")]
    return picked


def _select_by_spec(spec):
    picked, missing = [], []
    for token in [t.strip() for t in spec.split(",") if t.strip()]:
        if token in CASE_BY_NAME:
            hits = [CASE_BY_NAME[token]]
        else:
            hits = [c for c in CASES if token in c["name"]]
        if not hits:
            missing.append(token)
        for c in hits:
            if c not in picked:
                picked.append(c)
    if missing:
        print("[bw_sweep] ERROR: no case matches %s" % ", ".join(missing))
        print("[bw_sweep] known cases:\n  " + "\n  ".join(c["name"] for c in CASES))
        sys.exit(2)
    return picked


def parse_args(argv=None):
    ap = argparse.ArgumentParser(
        formatter_class=argparse.RawDescriptionHelpFormatter,
        description=__doc__)
    ap.add_argument("--bdf", default=DEFAULT_BDF)
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default=None,
                    help="default log/bw_sweep_<YYYYmmdd_HHMMSS>")
    ap.add_argument("--cases", default=None,
                    help="comma-separated case names (exact or substring)")
    ap.add_argument("--phase", default=None,
                    help="source-curve phase filter: P0 (nc family + hmc), "
                         "P1 (allocating hints), P2 (the HDM row). "
                         "Comma-separated; applies on top of --cases.")
    ap.add_argument("--allow-device-hdm", action="store_true",
                    help="include the HDM source row, which drives DEVICE "
                         "requests at HDM PAs. Misdriving target_hdm wedges "
                         "the DCOH until a power cycle, so run this only with "
                         "an operator present.")
    ap.add_argument("--include-hot", action="store_true",
                    help="also run the HOT families (HDM.sat, HDM.knee*). They "
                         "re-read a cache-resident window, so they report host "
                         "cache RESIDENCY under the target's name rather than a "
                         "memory rate (hdm_access.md §5). Cold is the default; "
                         "this is the special case.")
    ap.add_argument("--sizes", default=None,
                    help="comma-separated working-set sizes overriding the "
                         "device ladders, e.g. 2M,8M")
    ap.add_argument("--cold-curves", action="store_true",
                    help="SRC curves only: emit the initial-state "
                         "(--repeat-with-setup) cell at EVERY ladder size "
                         "instead of the steady-state family — the cold "
                         "counterpart of the source curves. With --sizes, "
                         "restrict WITHIN each row's declared ladder (never "
                         "add new sizes to it).")
    ap.add_argument("--quick", action="store_true",
                    help="2 ladder points per case, 1000 ms host windows")
    ap.add_argument("--chain", choices=("safe", "queued"), default="queued",
                    help="TGEN task chaining for device cells (default queued: "
                         "bandwidth needs the requeue gap hidden)")
    ap.add_argument("--trace", dest="trace", action="store_true", default=True,
                    help="add a --trace-window companion cell per device case "
                         "(latency under load); on by default")
    ap.add_argument("--no-trace", dest="trace", action="store_false")
    ap.add_argument("--pmon", action="store_true",
                    help="add PMON-group companion cells at the plateau point")
    ap.add_argument("--force-shared", action="store_true",
                    help="start even if another process is already driving the "
                         "TGEN / CLST / PMON (see preflight_exclusive)")
    ap.add_argument("--no-plots", action="store_true")
    ap.add_argument("--list-cases", action="store_true")
    ap.add_argument("--selftest", action="store_true",
                    help="offline checks; no root, no hardware")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the argv of every cell and exit")
    args = ap.parse_args(argv)
    if args.sizes:
        args.sizes = [parse_size(t) for t in args.sizes.split(",") if t.strip()]
    return args


def restore_sigpipe():
    """`bw_sweep.py --dry-run | head` must die quietly, not dump a
    BrokenPipeError traceback.  Python installs SIG_IGN for SIGPIPE; put the
    default handler back for a plain stdout CLI.

    Also force line buffering: a sweep runs for tens of minutes and its output
    is usually piped or tee'd, where block buffering would hide the progress
    lines behind the child processes' own output.
    """
    if hasattr(signal, "SIGPIPE"):
        signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except (AttributeError, ValueError):
        pass


def main(argv=None) -> int:
    restore_sigpipe()
    args = parse_args(argv)

    if args.selftest:
        return do_selftest()
    if args.list_cases:
        for c in CASES:
            print("%-34s %-4s %s" % (c["name"], c.get("phase", "-"),
                                     " ".join(c["flags"])))
        return 0

    cases = select_cases(args.cases, args.phase, args.allow_device_hdm,
                         args.include_hot)
    if not cases:
        print("[bw_sweep] no cases selected")
        return 2

    if args.out_dir:
        out_dir = args.out_dir
    else:
        stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        out_dir = os.path.join("log", "bw_sweep_%s" % stamp)
    args.csv_path = os.path.join(out_dir, "bw.csv")
    cells = plan_cells(cases, args)

    if args.dry_run:
        for i, cell in enumerate(cells, 1):
            print("# %d/%d %s ws=%s" % (i, len(cells), cell["name"],
                                        fmt_size(cell["ws"])))
            print(" ".join(shlex.quote(a) for a in cell["argv"]))
        return 0

    if os.geteuid() != 0:
        print("[bw_sweep] note: not root; each cell runs under sudo "
              "(MMIO, pagemap and MSR access all need it)")

    raw_dir = os.path.join(out_dir, "raw")
    plots_dir = os.path.join(out_dir, "plots")
    for d in (out_dir, raw_dir, plots_dir):
        os.makedirs(d, exist_ok=True)
    manifest_path = os.path.join(out_dir, "run_manifest.json")

    print("[bw_sweep] out-dir  %s" % out_dir)
    print("[bw_sweep] cells    %d over %d cases" % (len(cells), len(cases)))
    if not preflight_exclusive(args.force_shared):
        return 2
    # Node 2 is the CPU-less HDM node; it needs hugetlb whenever ANY cell
    # allocates there, and reserving is best-effort (a CPU-less node may
    # refuse, in which case bw_alloc falls back to 4 KiB pages and the row's
    # duty column says so).
    #
    # Keyed on the cell's own --target, NOT on gated_hdm: that gate marks a
    # DEVICE actor driving HDM PAs (the wedge risk), but the host HDM rows
    # allocate on node 2 just the same while carrying no gate at all. Keying
    # on the gate silently dropped node 2 for a host-only HDM plan and put a
    # 256 MiB buffer on 4 KiB pages.
    hp_nodes = ((0, 1, 2)
                if any("hdm" in c["argv"][c["argv"].index("--target") + 1]
                       for c in cells if "--target" in c["argv"])
                else (0, 1))
    hp_report = reserve_hugepages(cells, hp_nodes)
    print("[bw_sweep] arming BAR on %s" % args.bdf)
    enable_bar(args.bdf)

    manifest = {
        "tool": "python/bandwidth/bw_sweep.py",
        "started_utc": utc_now_iso(),
        "finished_utc": None,
        "bdf": args.bdf,
        "bin_dir": args.bin_dir,
        "out_dir": out_dir,
        "csv": args.csv_path,
        "quick": args.quick,
        "chain": args.chain,
        "trace_companions": args.trace,
        "pmon_companions": args.pmon,
        "phase": args.phase,
        "cold_curves": args.cold_curves,
        "allow_device_hdm": args.allow_device_hdm,
        "cell_timeout_s": CELL_TIMEOUT_S,
        "hugepages": hp_report,
        "total_cells": len(cells),
        "cells": [],
    }

    def save_manifest():
        with open(manifest_path, "w") as f:
            json.dump(manifest, f, indent=2)
            f.write("\n")

    save_manifest()
    n_fail = 0
    t_start = time.time()

    for idx, cell in enumerate(cells, 1):
        tag = sanitize("%s__%s" % (cell["name"], fmt_size(cell["ws"])))
        log_path = os.path.join(raw_dir, tag + ".log")
        entry = {"index": idx, "case": cell["name"], "ws_bytes": cell["ws"],
                 "ws_label": fmt_size(cell["ws"]), "argv": cell["argv"],
                 "log": os.path.relpath(log_path, out_dir), "attempts": []}

        rc, elapsed, timed_out = run_cell(cell["argv"], log_path)
        entry["attempts"].append({"rc": rc, "elapsed_s": round(elapsed, 3),
                                  "timed_out": timed_out})
        print("[bw_sweep] %3d/%d %-46s ws=%-5s rc=%-3d %6.1fs"
              % (idx, len(cells), cell["name"], fmt_size(cell["ws"]), rc, elapsed))

        if rc != 0:
            # A wedged generator poisons every following cell, so recover
            # before deciding whether this cell is really broken.
            print("[bw_sweep]      rc=%d -> reset ladder, one retry" % rc)
            reset_ladder(args)
            rc, elapsed, timed_out = run_cell(cell["argv"], log_path)
            entry["attempts"].append({"rc": rc, "elapsed_s": round(elapsed, 3),
                                      "timed_out": timed_out, "after_reset": True})
            print("[bw_sweep] %3d/%d %-46s ws=%-5s rc=%-3d %6.1fs (retry)"
                  % (idx, len(cells), cell["name"], fmt_size(cell["ws"]),
                     rc, elapsed))
            if rc != 0:
                # Never abort the sweep: one dead corner must not cost the
                # other 60 cells.
                print("[bw_sweep]      FAILED twice, recording and continuing")
                reset_ladder(args)

        entry["final_rc"] = rc
        entry["ok"] = (rc == 0)
        n_fail += 0 if rc == 0 else 1
        manifest["cells"].append(entry)
        save_manifest()

    manifest["finished_utc"] = utc_now_iso()
    manifest["failed_cells"] = n_fail
    manifest["wall_seconds"] = round(time.time() - t_start, 1)
    save_manifest()

    print("[bw_sweep] done: %d/%d cells ok in %.0f s"
          % (len(cells) - n_fail, len(cells), time.time() - t_start))
    print("[bw_sweep] csv      %s" % args.csv_path)
    print("[bw_sweep] manifest %s" % manifest_path)

    if not os.path.exists(args.csv_path):
        print("[bw_sweep] WARNING: %s was never created - every cell failed "
              "before its CSV append" % args.csv_path)
        return 1 if n_fail else 0

    if not args.no_plots:
        plot = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                            "plot_bw.py")
        cmd = [sys.executable, plot, "--csv", args.csv_path,
               "--out-dir", plots_dir]
        print("[bw_sweep] plots: %s" % " ".join(shlex.quote(c) for c in cmd))
        try:
            subprocess.run(cmd, timeout=600)
        except (OSError, subprocess.TimeoutExpired) as exc:
            print("[bw_sweep] WARNING: plotting failed: %s" % exc)

    return 0


if __name__ == "__main__":
    sys.exit(main())
