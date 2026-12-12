#!/usr/bin/env python3
"""device_admission / experiment=window -- drive device concurrency, watch the host.

Design spec:   doc/specs/2026-09-08-device-outstanding-window-ds.zh.md (the authority)
Execution:     doc/specs/2026-09-08-device-admission-plan.zh.md
Results owner: doc/opened_issues/device_admission/README.md
Actor:         bin/bw_run --actor device (this experiment writes no C of its own)

THE QUESTION (ds section 1). When the device is allowed more concurrency, does
throughput keep rising -- or does the extra concurrency only turn into more
outstanding requests, more host tracking occupancy, and more waiting? Reviewer
point 3 needs those three apart: not enough concurrency, a limit inside the
device IP, and host coherence pressure.

TWO CONCURRENCY AXES, AND THEY ARE NOT THE SAME MEASUREMENT
-----------------------------------------------------------
  --axis window    the ds's axis. TGEN_WINDOW_CTRL caps the GLOBAL number of
                   AXI requests that have been accepted and not yet completed,
                   shared by both engines. N is a CONTROLLED variable and
                   outstanding_mean is bounded by it.
                   NEEDS A BITSTREAM WITH THE LIMITER. There is none as of
                   2026-09-08 (TGEN_WINDOW_CAP reads 0 on the 2026-08-22
                   image), and this runner REFUSES the axis rather than
                   quietly running unbounded cells under capped names.

  --axis offered   what the 2026-08-22 bitstream can do. TGEN_RATE caps the
                   OFFERED LOAD; concurrency is then whatever the path grants,
                   and outstanding_mean is MEASURED, not set. Plus the two
                   anchors that image does have: TGEN_MODE_SERIALIZE (one
                   outstanding request per engine, the floor) and unpaced
                   (the ceiling).

The ds forbids substituting the rate cap FOR the window -- "不用 issue-rate cap
代替" -- and this runner does not: an `offered` row never fills
`max_outstanding`, its `regime` says which anchor it is, and every figure drawn
from it is labelled by offered load or by MEASURED mean outstanding. What the
two axes share is the instrument set, the schema, the gates and the reduction,
which is the point of writing them into one runner.

WHY bw_run's OWN PMON AND NOT `perf`
------------------------------------
The primary host instrument here is the CHA TOR pair on the CXL.cache queue
(TOR_OCCUPANCY/TOR_INSERTS.PRQ_NON_IOSF, bw_pmon group 11 `prq_occ`), and it
has to be WORK minus IDLE -- an absolute occupancy over a busy window says
nothing against ambient. bw_run already brackets exactly that way, so the
counters are programmed once, inside the process that owns the stream. A second
owner of the uncore freeze bit is how a run silently reads zeros
(project_uncore_pmon_freeze_gotcha), so this campaign runs no `perf` at all and
gives up the CXL CM link counters in exchange. Those live in
device_bw_ceiling.
"""

import argparse
import fcntl
import json
import math
import os
import random
import re
import shlex
import subprocess
import sys
import time
from datetime import datetime, timezone

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
BW_RUN = os.path.join(REPO, "bin", "bw_run")
LOGDIR = os.path.join(REPO, "log", "device_admission")
# The SHARED rig lock. The FPGA, the CLST monitor and the CHA PMON are process
# singletons; every campaign in this repo takes THIS file. Exclusion is flock,
# not the file body -- a non-empty .rig.lock is history, not a holder.
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")

BDF = "0000:bd:00.1"
SCHEMA = 1

# `comm` is 15 bytes, so a longer binary name here matches nothing and the
# tenant wait silently becomes a no-op.
RIG_BINS = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|walker_probe"
    r"|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr"
    r"|hitme_s1_batch_|hitme_bwlat_pro|cha_imc_bottlen|imc_pa_map_prob"
    r"|dram_bwlat_prob|dram_rw_bwlat_p|rsf_ws_bwlat_pr|osb_upi_bwlat_p)$"
)

# ---- the frozen construction (ds section 3) -------------------------------
# ALLOCATION and WORKING SET are different things and the ds separates them on
# purpose. The allocation is always 1 GiB of 2 MiB hugepages so the buffer is
# PA-contiguous and a small working set does not degenerate into many tiny
# host-requeued tasks; --window-bytes then picks how much of it the device
# revisits on every pass. A 64 KiB working set on 4 KiB pages would be a
# different experiment.
ALLOC_BYTES = "1G"          # the largest working set; smaller ones scale down
# THE ALLOCATION IS SIZED TO THE WORKING SET, with a floor. Every cell used to
# allocate and CLFLUSH a whole 1 GiB buffer, and `--setup cold` walks all of it
# -- several seconds of wall per cell that a 64 KiB working set never touches.
# The floor keeps what the allocation is FOR: 2 MiB hugepages, several of them,
# so the buffer is PA-contiguous and one pass does not degenerate into many
# tiny host-requeued tasks. 16 MiB is eight hugepages, far above every working
# set below it.
ALLOC_FLOOR_BYTES = 16 << 20
HP = "2M"
MAX_TIMES = "262144"
PORTS = "2"
SETUP = "cold"
PLD_CLOCK_HZ = 400e6                     # must match the loaded bitstream
CHA_CLOCK_HZ = 2.3e9                     # uncore pinned at 0x620 = 0x1717
INTERFACE_GBPS = 2 * PLD_CLOCK_HZ * 64 / 1e9    # 51.2 GB/s per direction
PMON_GROUP = 11                          # bw_pmon `prq_occ`

# The three main working sets the user approved (ds section 3). The names are
# BINARY capacity labels, matching this paper's convention: 64KB means
# 64 * 2**10 bytes. The CSV always carries the exact byte count.
WS_MAIN = (
    ("64KB", 64 << 10),        # at or under the DCOH host cache (256 KiB)
    ("1MB",  1 << 20),         # over the DCOH, still far under the host LLC
    ("1GB",  1 << 30),         # over both; every allocating hint misses
)
WS_CONTROL = (
    ("256KB", 256 << 10),      # the DCOH capacity edge
    ("384KB", 384 << 10),
    ("16MB",  16 << 20),       # the middle rung
)

# op -> (dir, bw_run hint name, legend label). Read family only this round;
# the write family is gated behind --family write and its own smoke, because
# an AXI write completes on B and that is a different service time.
OPS_READ = (
    ("rd_shared", ("rd", "shared", "RdShared")),
    ("rd_owned",  ("rd", "owned",  "RdOwn")),
    ("rd_nc",     ("rd", "nc",     "RdCurr")),
)
OPS_WRITE = (
    ("wr_owned",  ("wr", "owned",   "RdOwnNoData")),
    ("wr_nc",     ("wr", "nc",      "WOWrInvF")),
    ("wr_push",   ("wr", "nc_push", "ItoMWr")),
)

ROWS = {"s1dram": "dram:1", "s0dram": "dram:0"}
# LS first (the device's own socket, Path 2), then across UPI (Path 4).
ROW_ORDER = ("s1dram", "s0dram")
ROW_HOME = {"s1dram": "LS", "s0dram": "RS"}

# ---- the ladders ----------------------------------------------------------
# WINDOW axis: the ds's N ladder. 0 is NOT a rung -- it is the `unbounded`
# anchor and gets its own category position, never a place on the log2 axis.
WINDOW_LADDER = (1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048)

# OFFERED axis: aggregate offered load over both ports, in Mops/s. Powers of
# two by ratio so the axis is a clean log2 and every op's knee is bracketed by
# the same positions -- RdCurr saturates near the 796 Mops/s interface, the
# allocating hints an order of magnitude below it, and one ladder has to
# straddle both.
OFFERED_LADDER = (5, 10, 20, 40, 80, 160, 320, 640)

TARGET_STREAM_S = 1.2      # hardware seconds of traffic per cell
# 1.2 s, not 2.0: 870 cells is the whole campaign's wall clock, and the
# instrument does not need 2 s. The 2026-09-08 construction smoke read
# TOR_INSERTS.PRQ_NON_IOSF at exactly 1.0000 per device op over a 21 ms
# window, so the counters are not what a longer cell buys.
PILOT_STREAM_S = 0.5       # the calibration pass is deliberately short
CELL_TIMEOUT_S = 300.0

# ONE TASK PER PASS is the actor's shape, so a small working set is a huge
# number of task launches and the host cannot issue them for free. MEASURED
# 2026-09-08 on the first LS campaign: a 64 KiB cell asked for 2.0 hardware
# seconds, got 1,428,547 loops, and took 42.97 s of wall for them --
# (42.97 - 2.00) / 1428547 = 28.7 us per launch. Without a cap that is 88 s of
# wall per cell and a duty of 0.047.
#
# So the loop count is bounded by a WALL budget as well as a traffic target,
# and the small working sets get a shorter stream rather than a longer wall.
# Their throughput is a hardware-frame number and is unharmed; their wall-frame
# occupancies are gated out by duty either way, so buying more of them with
# 20x the wall clock buys nothing.
TASK_LAUNCH_S = 30e-6      # measured, see above
WALL_BUDGET_S = 5.0        # per cell, excluding allocation and the cold flush

# ---- the frozen schema (ds section 7) -------------------------------------
# The column order up to `raw_path` is the ds's, verbatim. Three columns are
# APPENDED after it for the offered axis, which the ds did not need because it
# assumed the limiter: appending keeps the frozen prefix intact for any reader
# that slices by position.
CSV_COLUMNS = (
    "schema_version,run_id,cell_id,experiment,row,op,hint,ports,window_scope,"
    "window_bytes,alloc_bytes,max_outstanding,regime,rep,phase,counter_group,"
    "axi_hz,cha_hz,measure_cycles,host_window_ns,issued_ops,completed_ops,"
    "outstanding_start,outstanding_end,outstanding_acc,outstanding_mean,"
    "outstanding_max,reserved_max,"
    "p0_req_valid,p0_req_stall,p0_req_fire,p1_req_valid,p1_req_stall,p1_req_fire,"
    "p0_window_blocked,p1_window_blocked,p0_limiter_other_idle,"
    "p1_limiter_other_idle,p0_producer_idle,p1_producer_idle,"
    "p0_w_valid,p0_w_stall,p0_w_fire,p1_w_valid,p1_w_stall,p1_w_fire,"
    "request_valid_duty,ip_backpressure_frac,ip_backpressure_cycles_frac,"
    "ip_backpressure_ns_per_req,window_blocked_frac,accepted_gb_s,"
    "achieved_mops,achieved_gb_s,completion_latency_mean_ns,host_source,"
    "host_tor_mean_entries,requester_tor_mean_entries,host_tor_residency_ns,"
    "host_prq_inserts,host_prq_inserts_per_op,host_prq_rejects_per_insert,"
    "host_sf_evictions_per_op,imc_cas_rd_per_op,imc_cas_wr_per_op,"
    "cxl_req_inserts_per_op,cxl_req_ne_frac,cxl_req_full_frac,"
    "link_util_h2d,link_util_d2h,hmc_installs,hmc_evictions,"
    "boundary_overhead_frac,valid,gate_flags,raw_path,"
    "concurrency_axis,rung_mops,serialize"
).split(",")


# ------------------------------------------------------------------ #
# pure helpers -- the selftest is written against exactly these        #
# ------------------------------------------------------------------ #

def loops_for(window_bytes, expected_mops, target_s=TARGET_STREAM_S,
              wall_budget_s=WALL_BUDGET_S):
    """--loops so the stream runs for about @target_s hardware seconds.

    One pass walks window_bytes/64 lines, so the loop count is the target op
    count divided by that. Always at least 2 on a window small enough to be
    resident: pass 1 is the fill and the ds asks for steady state, not the
    fill, so a 1-loop small-window cell would be the twin experiment's
    measurement wearing this one's name.
    """
    lines = max(1, int(window_bytes) // 64)
    n = math.ceil(target_s * float(expected_mops) * 1e6 / lines)
    n = max(1, int(n))
    # The wall cap. One pass costs its own traffic plus one task launch, so the
    # budget divides by the sum -- not by the launch cost alone, or a large
    # working set (where traffic dominates) would be allowed an unbounded wall.
    per_loop_s = TASK_LAUNCH_S + lines / (float(expected_mops) * 1e6)
    n_wall = max(1, int(wall_budget_s / per_loop_s))
    n = min(n, n_wall)
    if lines <= (1 << 20) // 64 and n < 2:      # <= 1 MiB and a single pass
        n = 2
    return n


def alloc_for(ws_bytes):
    """The allocation a working set needs: itself, but never under the floor.
    Returns a bw_run --ws-bytes string. Pure."""
    n = max(int(ws_bytes), ALLOC_FLOOR_BYTES)
    return f"{n >> 20}M" if n < (1 << 30) else f"{n >> 30}G"


def build_cmd(row, op, ws_bytes, rung, loops, csv_path, case, tag,
              axis="offered", bdf=BDF, family="read"):
    """The exact bw_run command line for one cell. Pure, and the only place a
    cell's shape is decided -- the selftest reads it back."""
    spec = dict(OPS_READ + OPS_WRITE)[op]
    d, hint, _label = spec
    cmd = [BW_RUN,
           "--bdf", bdf,
           "--actor", "device",
           "--dir", d,
           "--hint", hint,
           "--target", ROWS[row],
           "--ws-bytes", alloc_for(ws_bytes),
           "--window-bytes", str(int(ws_bytes)),
           "--hp", HP,
           "--loops", str(int(loops)),
           "--max-times", MAX_TIMES,
           "--ports", PORTS,
           "--setup", SETUP,
           "--pmon-group", str(PMON_GROUP),
           "--imc",
           "--case", case,
           "--csv", csv_path,
           "--tag", tag]
    if axis == "window":
        # The ds's axis. rung is N; the `serialize` and `unbounded` anchors
        # both map onto it (N=1 is not serialize -- serialize is one per
        # ENGINE, N=1 is one in total -- so the anchor stays separate).
        cmd += ["--rate-mops", "0",
                "--max-outstanding", str(int(rung if rung != "U" else 0))]
    elif rung == "S":
        # TGEN_MODE_SERIALIZE: one outstanding request per ENGINE. On two
        # ports that is a global window of 2, not 1, and it is the smallest
        # concurrency the 2026-08-22 bitstream can produce.
        cmd += ["--rate-mops", "0", "--serialize"]
    else:
        cmd += ["--rate-mops", str(int(0 if rung == "U" else rung))]
    return cmd


def parse_notes(stdout):
    """The `notes : k=v;k=v` line of a bw_run report, as a dict.

    Absent keys stay absent rather than defaulting to 0: bw_run prints a
    channel's counters only when that channel offered, so a read row has no
    `aw_*` keys at all, and 0 is a legitimate measured value for several of
    the ones it does print.
    """
    for line in stdout.splitlines():
        s = line.strip()
        if not s.startswith("notes"):
            continue
        _, _, body = s.partition(":")
        out = {}
        for kv in body.strip().split(";"):
            if "=" in kv:
                k, _, v = kv.partition("=")
                out[k.strip()] = v.strip()
        return out
    return {}


def fnum(d, key):
    """A note value as float, or None when the key is absent or unparsable.
    None reaches the CSV as an empty field -- never as 0."""
    v = d.get(key)
    if v is None:
        return None
    try:
        return float(v)
    except ValueError:
        return None


# EVERY OCCUPANCY HERE IS NORMALISED BY THE HARDWARE FRAME, and that is a
# measured decision, not a convention.
#
# A cell has two windows: `hw_s`, the engine's busy time, and `wall_s`, the
# whole stream call including the host's task-requeue gaps. Throughput is a
# hardware-frame number, so an occupancy on the same figure has to be one too
# or the two panels are not the same experiment.
#
# The counters make that the right choice as well as the consistent one. Both
# numerators only accrue while the device is streaming: TOR occupancy is WORK
# minus IDLE, so ambient is already gone and a requeue gap adds nothing; and
# the AXI in-flight integral drains toward zero in the same gap. Dividing
# either by the longer wall would report a SMALLER occupancy merely because the
# host was slow to re-queue.
#
# MEASURED 2026-09-08, one 64 KiB cell at duty 0.047:
#   acc / (hw_s * f_axi) = 85.9 outstanding -> 117 ns per request by Little's
#                          law, which is a device-cache hit
#   acc / bstat_cycles   = 4.0, an artefact of the gaps and nothing else
#
# The duty is still recorded and still flagged, because it changes what the
# cell IS: at 0.047 the device gets a 29 us idle after every 1.4 us of work, so
# the DCOH and the host queues drain completely between tasks. Such a cell is a
# train of short bursts and its numbers are burst averages -- correct, and not
# a steady state. `G_FRAME:burst_duty` says so on the row.
#
# IT IS NOT A SUPPRESSION, and that matters: the 64 KiB cells are where the
# device serves everything out of its own cache, and their host counters are
# real zeros (1083 TOR inserts for 1.46e9 device reads). Blanking them as
# "diluted" would delete the finding.
MIN_DUTY_FOR_STEADY = 0.90


def derive(notes, seconds, completed_ops, axis, rung):
    """Every derived quantity in ds section 5.1/5.2, from one cell's counters.

    Pure. Split out from the runner so the fixtures can drive it with hand
    written counter sets -- which is where the unit errors this experiment can
    make (a per-port fraction over a joint denominator, a configured N read as
    a measured mean, entries confused with residency) are actually caught.
    """
    o = {}
    cyc = fnum(notes, "bstat_cycles")
    o["measure_cycles"] = cyc

    # --- request channel, per port, aggregated over PORT-CYCLES -------------
    # The denominator is the sum over ports, never one port's, or a two-port
    # percentage can exceed 100.
    v = s = f = 0.0
    have = False
    for p in (0, 1):
        pv = fnum(notes, f"bstat_p{p}_ar_valid")
        ps = fnum(notes, f"bstat_p{p}_ar_stall")
        pf = fnum(notes, f"bstat_p{p}_ar_fire")
        o[f"p{p}_req_valid"] = pv
        o[f"p{p}_req_stall"] = ps
        o[f"p{p}_req_fire"] = pf
        if pv is not None:
            v += pv; have = True
        if ps is not None:
            s += ps
        if pf is not None:
            f += pf
        for ch in ("w",):
            o[f"p{p}_{ch}_valid"] = fnum(notes, f"bstat_p{p}_{ch}_valid")
            o[f"p{p}_{ch}_stall"] = fnum(notes, f"bstat_p{p}_{ch}_stall")
            o[f"p{p}_{ch}_fire"] = fnum(notes, f"bstat_p{p}_{ch}_fire")
    # A write row's request channel is AW, not AR. Fall back to it when the
    # read channel never offered, so a write cell is not silently all-empty.
    if not have or v == 0.0:
        v = s = f = 0.0
        for p in (0, 1):
            pv = fnum(notes, f"bstat_p{p}_aw_valid")
            ps = fnum(notes, f"bstat_p{p}_aw_stall")
            pf = fnum(notes, f"bstat_p{p}_aw_fire")
            if pv is not None:
                o[f"p{p}_req_valid"] = pv; v += pv
            if ps is not None:
                o[f"p{p}_req_stall"] = ps; s += ps
            if pf is not None:
                o[f"p{p}_req_fire"] = pf; f += pf

    nports = int(PORTS)
    if cyc and cyc > 0:
        o["request_valid_duty"] = v / (nports * cyc)
        o["ip_backpressure_cycles_frac"] = s / (nports * cyc)
    if v > 0:
        o["ip_backpressure_frac"] = s / v
    if f > 0:
        o["ip_backpressure_ns_per_req"] = s / f / PLD_CLOCK_HZ * 1e9
        if cyc and cyc > 0:
            o["accepted_gb_s"] = 64.0 * f / cyc * PLD_CLOCK_HZ / 1e9

    # --- outstanding -------------------------------------------------------
    rd_acc = fnum(notes, "bstat_rd_inflight_acc")
    wr_acc = fnum(notes, "bstat_wr_inflight_acc")
    acc = None
    if rd_acc is not None or wr_acc is not None:
        acc = (rd_acc or 0.0) + (wr_acc or 0.0)
    o["outstanding_acc"] = acc
    # The ds writes this as sum O(t) / cycles. `bstat_cycles` free-runs from the
    # arm to the shutter and so spans the requeue gaps, during which O drains
    # toward zero -- so on a low-duty cell that ratio measures the gaps, not the
    # concurrency. Normalised by the hardware frame instead, for the reason
    # recorded at MIN_DUTY_FOR_STEADY; the two are the same number whenever
    # duty is near 1, which is every cell the ds envisaged.
    if acc is not None and seconds and seconds > 0:
        o["outstanding_mean"] = acc / (PLD_CLOCK_HZ * seconds)
    rd_max = fnum(notes, "bstat_rd_inflight_max")
    wr_max = fnum(notes, "bstat_wr_inflight_max")
    if rd_max is not None or wr_max is not None:
        # A WATERMARK SINCE CLEAR_ARM, not an interval max. The ds asks for an
        # interval watermark and the 2026-08-22 bstat has none, so this is
        # reported under its own name and never as "the max during the
        # measurement".
        o["outstanding_max"] = (rd_max or 0.0) + (wr_max or 0.0)
    if acc and completed_ops:
        # Little's law, and it only means the mean AXI latency in steady state
        # with the boundary occupancy change negligible -- which G_STEADY is
        # what checks.
        o["completion_latency_mean_ns"] = acc / completed_ops / PLD_CLOCK_HZ * 1e9

    # --- window gating -----------------------------------------------------
    # There is no limiter in the 2026-08-22 bitstream, so nothing can be
    # blocked by a window that does not exist. That is a measured 0 for the
    # `offered` axis and an unmeasured NA for the `window` axis until the
    # counters ship -- the two are written differently on purpose.
    if axis == "offered":
        o["window_blocked_frac"] = 0.0
        for p in (0, 1):
            o[f"p{p}_window_blocked"] = 0.0

    # --- throughput --------------------------------------------------------
    if seconds and seconds > 0 and completed_ops:
        o["achieved_mops"] = completed_ops / seconds / 1e6
        o["achieved_gb_s"] = completed_ops * 64.0 / seconds / 1e9

    # --- host ---------------------------------------------------------------
    # TOR_OCCUPANCY is entry-cycles summed over the CHAs of a socket, so mean
    # entries needs a clock and a window. The uncore is PINNED at 2.3 GHz and
    # the window is the stream's hardware seconds; ds section 5.2 allows the
    # fixed f_cha*T form provided both are recorded, which the manifest does.
    #
    # THE PER-SOCKET SPLIT MATTERS. The device sits on socket 1. On a
    # socket-0-homed row its request enters socket 1's CHA on PRQ and is
    # forwarded to socket 0's home, which sees it on RRQ -- not PRQ. So the
    # PRQ pair is a REQUESTER-side quantity on both rows, and summing the two
    # sockets would add a requester queue to a home queue.
    #
    # THE HARDWARE FRAME, for the reason recorded at MIN_DUTY_FOR_STEADY.
    occ_s = {0: fnum(notes, "pmon_s0_e0"), 1: fnum(notes, "pmon_s1_e0")}
    ins_s = {0: fnum(notes, "pmon_s0_e1"), 1: fnum(notes, "pmon_s1_e1")}
    occ = fnum(notes, "pm_TOR_OCCUPANCY.PRQ_NON_IOSF")
    ins = fnum(notes, "pm_TOR_INSERTS.PRQ_NON_IOSF")
    rej = fnum(notes, "pm_RxC_INSERTS.PRQ_REJ")
    wall = fnum(notes, "wall_s")
    duty = (seconds / wall) if (wall and seconds) else None
    # Under a low duty the wall-frame occupancies are not the steady-state
    # quantities their names promise, so they are left EMPTY with a flag rather
    # than published diluted. Throughput comes from the hardware frame and is
    # unaffected; it stays.
    if occ is not None and seconds and seconds > 0:
        o["host_tor_mean_entries"] = occ / (CHA_CLOCK_HZ * seconds)
    if occ_s[1] is not None and seconds and seconds > 0:
        o["requester_tor_mean_entries"] = occ_s[1] / (CHA_CLOCK_HZ * seconds)
    if occ is not None and ins:
        o["host_tor_residency_ns"] = occ / ins / CHA_CLOCK_HZ * 1e9
    o["host_prq_inserts"] = ins
    if ins is not None and completed_ops:
        o["host_prq_inserts_per_op"] = ins / completed_ops
    if rej is not None and ins:
        o["host_prq_rejects_per_insert"] = rej / ins

    # bw_run emits the READ ratio ready-made but only the raw write count, so
    # the write side is normalised here. Deriving it from the raw count is not
    # optional bookkeeping: a write row with no per-op figure would silently
    # read as "no DRAM writes" instead of "not divided yet".
    cas_rd = fnum(notes, "imc_cas_rd_per_op")
    cas_wr_raw = fnum(notes, "imc_cas_wr")
    o["imc_cas_rd_per_op"] = cas_rd
    o["imc_cas_wr_per_op"] = ((cas_wr_raw / completed_ops)
                              if (cas_wr_raw is not None and completed_ops)
                              else None)
    o["host_source"] = classify_source(cas_rd)

    o["host_window_ns"] = seconds * 1e9 if seconds else None

    # How much of the measured window was the HOST re-queuing tasks rather than
    # the device streaming. One task walks one pass of the working set, so a
    # small window is thousands of short tasks and this is not negligible.
    # Throughput uses the hardware frame and is unaffected; `outstanding_mean`
    # divides by the whole armed window, so at a small working set it is a
    # lower bound and this is the number to read beside it.
    if wall and seconds:
        o["boundary_overhead_frac"] = max(0.0, (wall - seconds) / wall)
    return o


def classify_source(cas_rd_per_op):
    """Where the data came from, from the iMC read count per device op.

    A DRAM-served read is one CAS per op. A read served out of the host LLC or
    the device's own HMC costs none. Anything in between is a MIXTURE and gets
    said so -- the ds forbids calling a whole ladder DRAM-served without a
    witness per cell.
    """
    if cas_rd_per_op is None:
        return "unverified"
    if cas_rd_per_op >= 0.80:
        return "dram"
    if cas_rd_per_op <= 0.20:
        return "cache"
    return "mixed"


def gates(row_notes, d, seconds, completed_ops, axis, rung):
    """Every validity gate in ds section 5.3 that this instrument can decide.

    Returns (valid, [flag, ...]). A gate that cannot be evaluated on this
    bitstream is NAMED in the flags rather than silently passed -- a strict
    comparator, not a silent skip.
    """
    flags = []
    ok = True

    if row_notes.get("bstat_ok") != "1":
        flags.append("G_COUNTS:bstat_absent"); ok = False
    if "bstat_identities" in row_notes:
        flags.append("G_COUNTS:identities_fail"); ok = False
    if fnum(row_notes, "bstat_inflight_underflow"):
        # The sticky flag voids every occupancy figure in the batch.
        flags.append("G_COUNTS:inflight_underflow"); ok = False
    if row_notes.get("bstat_p0") == "never_offered":
        flags.append("G_COUNTS:p0_never_offered"); ok = False
    if not completed_ops:
        flags.append("G_FRAME:no_ops"); ok = False
    if seconds is not None and seconds < 0.05:
        flags.append("G_FRAME:short_window"); ok = False

    bo = d.get("boundary_overhead_frac")
    if bo is not None and bo > (1.0 - MIN_DUTY_FOR_STEADY):
        # NOT FATAL, and NOT a suppression. Every quantity on the row is
        # normalised by the hardware frame and is a correct BURST average; the
        # flag says the cell is a train of short bursts with a full drain
        # between them, so it is not a steady state and must not be read as a
        # saturation point.
        flags.append(f"G_FRAME:burst_duty={1.0 - bo:.3f}")
    if d.get("host_tor_mean_entries") is None:
        flags.append("G_CLOCK:no_host_pmon"); ok = False
    if d.get("achieved_gb_s") is None:
        flags.append("G_FRAME:no_throughput"); ok = False
    if d.get("host_source") in (None, "unverified"):
        flags.append("G_SOURCE:unverified")     # informative, not fatal

    # G_LIMIT / G_ID cannot be evaluated without the limiter's own counters;
    # say so rather than let a reader assume they passed.
    if axis == "window":
        if d.get("window_blocked_frac") is None:
            flags.append("G_LIMIT:no_window_counters")
    else:
        flags.append("G_LIMIT:na_no_limiter")

    return ok, flags


# ------------------------------------------------------------------ #
# environment                                                         #
# ------------------------------------------------------------------ #

def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def msr_read(reg):
    r = sh(["rdmsr", "-a", reg])
    return r.stdout.split()[0] if r.returncode == 0 and r.stdout.split() else ""


def enable_bar(bdf):
    sh(["setpci", "-s", bdf, "COMMAND=0x0006"])
    return sh(["setpci", "-s", bdf, "COMMAND"]).stdout.strip()


def unfreeze_uncore():
    """Clear MSR 0x2ff0 on the package-first CPU of each socket.

    A previous run that died between freeze and thaw leaves the box frozen and
    every uncore read comes back 0 with no error -- see
    project_uncore_pmon_freeze_gotcha.
    """
    done = []
    for cpu in (0, 32):
        if sh(["wrmsr", "-p", str(cpu), "0x2ff0", "0x0"]).returncode == 0:
            done.append(cpu)
    return done


def wait_clear(max_s):
    """Wait until no other rig tenant is running. The flock is the real
    exclusion; this catches a tenant that never took the lock."""
    t0 = time.time()
    while time.time() - t0 < max_s:
        r = sh(["ps", "-eo", "comm="])
        busy = [c for c in r.stdout.split() if RIG_BINS.match(c)]
        if not busy:
            return True
        print(f"[rig] waiting for {sorted(set(busy))}")
        time.sleep(5)
    return False


def window_capability(bdf):
    """Read TGEN_WINDOW_CAP straight off BAR2. Read-only, no driver, no reset:
    safe to call before the rig lock is even taken."""
    path = f"/sys/bus/pci/devices/{bdf}/resource2"
    try:
        import mmap
        import struct
        fd = os.open(path, os.O_RDONLY)
        try:
            m = mmap.mmap(fd, 4096, mmap.MAP_SHARED, mmap.PROT_READ)
            cap = struct.unpack_from("<Q", m, 0x0270)[0]
            ts = struct.unpack_from("<Q", m, 0x0010)[0]
            m.close()
        finally:
            os.close(fd)
    except Exception as e:                      # noqa: BLE001 -- reported, not raised
        return {"error": f"{type(e).__name__}: {e}"}
    return {"cap_raw": f"0x{cap:016x}",
            "magic_ok": (cap & 0xFFFF) == 0x574E,
            "version": (cap >> 16) & 0xFF,
            "bitstream_timestamp": f"0x{ts:012x}"}


# ------------------------------------------------------------------ #
# the matrix                                                          #
# ------------------------------------------------------------------ #

def build_matrix(rows, ops, ws_list, ladder, reps, axis, seed):
    """(row, ws) blocks; inside each block the (op, rung) pairs are shuffled
    with a fixed seed and bracketed by an unbounded anchor on each side.

    The anchors are what makes drift visible: if the block's leading and
    trailing unbounded cells disagree, everything between them moved for a
    reason the ladder did not cause.
    """
    cells = []
    rng = random.Random(seed)
    for rep in range(1, reps + 1):
        for row in rows:
            for ws_name, ws_bytes in ws_list:
                # EVERY op gets a U point, because U is a COLUMN of the figure
                # and not only a drift check. The first campaign shuffled
                # `ops x ladder` and then bracketed the block with two
                # `ops[0]` anchors, which left the unbounded column with one
                # curve out of three. The anchors stay -- they are the drift
                # check, and they are deliberately the same op at both ends of
                # the block so a difference between them means the block moved.
                inner = [(op, r) for op in ops for r in list(ladder) + ["U"]]
                rng.shuffle(inner)
                block = ([(ops[0], "U")] + inner + [(ops[0], "U")])
                if axis == "offered":
                    # The serialize anchor is the concurrency FLOOR and only
                    # the offered axis needs it; on the window axis N=1 is the
                    # floor and it is a real rung.
                    block = block[:1] + [(op, "S") for op in ops] + block[1:]
                for op, rung in block:
                    cells.append({"rep": rep, "row": row, "ws_name": ws_name,
                                  "ws_bytes": ws_bytes, "op": op, "rung": rung})
    return cells


def rung_label(rung):
    return {"U": "unbounded", "S": "serialize"}.get(rung, str(rung))


# ------------------------------------------------------------------ #
# selftest -- no hardware, no root                                    #
# ------------------------------------------------------------------ #

def selftest():
    fails = []

    def check(cond, what):
        if not cond:
            fails.append(what)

    check(RIGLOCK.endswith(os.path.join("log", "gdir_bw_lat", ".rig.lock")),
          "the rig lock is the SHARED one")
    check(len(CSV_COLUMNS) == len(set(CSV_COLUMNS)), "no duplicate CSV columns")
    check(CSV_COLUMNS[-3:] == ["concurrency_axis", "rung_mops", "serialize"],
          "the three appended columns are last, so the ds prefix is intact")
    check(CSV_COLUMNS[:5] == ["schema_version", "run_id", "cell_id",
                              "experiment", "row"], "ds column prefix")

    # loops sizing
    check(loops_for(1 << 30, 800.0, 2.0) == math.ceil(2.0 * 800e6 / ((1 << 30) // 64)),
          "1 GiB at 800 Mops/s: one pass is 21 ms, so 2 s takes 96 of them")
    check(loops_for(1 << 30, 5.0, 2.0) == 1,
          "1 GiB at 5 Mops/s: one pass already overshoots 2 s")
    check(loops_for(64 << 10, 5.0, 2.0) >= 2, "a small window gets >= 2 passes")
    # the wall cap, with the measured launch cost
    n64 = loops_for(64 << 10, 731.0, 2.0)
    check(n64 < 1428547,
          "the 64 KiB cell is wall-capped, not the 1.4 M loops that cost 43 s")
    check(n64 * (TASK_LAUNCH_S + 1024 / 731e6) <= WALL_BUDGET_S * 1.001,
          "the cap is a WALL budget: launches plus their own traffic")
    check(loops_for(1 << 30, 5.0, 2.0) == 1,
          "the wall cap never pushes a big-window cell below one pass")
    # the traffic formula, with the wall cap lifted so it cannot mask it
    check(loops_for(64 << 10, 100.0, 2.0, wall_budget_s=1e9)
          == math.ceil(2.0 * 100e6 / 1024),
          "loops = target ops / lines per pass")
    # The pilot uses a SHORTER target and it has to actually take effect: a
    # default argument is bound at def time, so a module-global tweak would
    # have changed nothing and every pilot cell would have run full length.
    check(loops_for(1 << 30, 800.0, PILOT_STREAM_S)
          < loops_for(1 << 30, 800.0, TARGET_STREAM_S),
          "the pilot target is passed explicitly, not via the module global")
    check(loops_for(1 << 20, 800.0, 2.0) >= 2,
          "a resident window never runs a single fill-only pass")

    # the command line
    c = build_cmd("s1dram", "rd_nc", 1 << 20, 40, 7, "/tmp/x.csv", "case", "tag")
    check("--rate-mops" in c and c[c.index("--rate-mops") + 1] == "40",
          "offered axis programs the rate")
    check("--max-outstanding" not in c, "offered axis never programs a window")
    check(c[c.index("--window-bytes") + 1] == str(1 << 20),
          "window-bytes is the WORKING SET")
    check(c[c.index("--ws-bytes") + 1] == "16M",
          "ws-bytes is the ALLOCATION and a 1 MiB working set gets the floor")
    check(alloc_for(64 << 10) == "16M" and alloc_for(1 << 20) == "16M",
          "a small working set never allocates more than the floor")
    check(alloc_for(1 << 30) == "1G" and alloc_for(16 << 20) == "16M",
          "a large working set allocates itself -- the floor is a floor")
    cw = build_cmd("s1dram", "rd_nc", 1 << 20, 8, 7, "/tmp/x.csv", "c", "t",
                   axis="window")
    check(cw[cw.index("--max-outstanding") + 1] == "8",
          "window axis programs N")
    check(cw[cw.index("--rate-mops") + 1] == "0",
          "window axis never paces as well")
    cs = build_cmd("s1dram", "rd_nc", 1 << 20, "S", 7, "/tmp/x.csv", "c", "t")
    check("--serialize" in cs, "the S anchor is TGEN_MODE_SERIALIZE")
    cu = build_cmd("s1dram", "rd_nc", 1 << 20, "U", 7, "/tmp/x.csv", "c", "t")
    check(cu[cu.index("--rate-mops") + 1] == "0", "the U anchor is unpaced")

    # notes parsing keeps absence absent
    n = parse_notes("notes         : a=1;b=2.5;c=x\n")
    check(n == {"a": "1", "b": "2.5", "c": "x"}, "notes parse")
    check(fnum(n, "missing") is None, "a missing key is None, not 0")
    check(fnum(n, "c") is None, "an unparsable value is None, not 0")

    # derived units -- these are the errors this experiment can actually make
    notes = {
        "bstat_ok": "1",
        "bstat_cycles": "1000",
        "bstat_p0_ar_valid": "400", "bstat_p0_ar_stall": "100",
        "bstat_p0_ar_fire": "300",
        "bstat_p1_ar_valid": "600", "bstat_p1_ar_stall": "300",
        "bstat_p1_ar_fire": "300",
        "bstat_rd_inflight_acc": "24000", "bstat_wr_inflight_acc": "0",
        "bstat_rd_inflight_max": "40", "bstat_wr_inflight_max": "0",
        "pm_TOR_OCCUPANCY.PRQ_NON_IOSF": "2300000",
        "pm_TOR_INSERTS.PRQ_NON_IOSF": "1000",
        "pmon_s1_e0": "2300000", "pmon_s1_e1": "1000",
        "imc_cas_rd_per_op": "0.98",
        "hw_s": "1.0", "wall_s": "1.01",   # duty 0.99: a healthy cell
    }
    d = derive(notes, seconds=1.0, completed_ops=600, axis="offered", rung=40)
    check(abs(d["ip_backpressure_frac"] - 0.4) < 1e-9,
          "stall fraction is PORT-CYCLE weighted (400/1000), not a per-port mean")
    check(abs(d["ip_backpressure_cycles_frac"] - 0.2) < 1e-9,
          "cycles fraction divides by ACTIVE PORTS * cycles, so it cannot exceed 1")
    check(abs(d["request_valid_duty"] - 0.5) < 1e-9, "valid duty over port-cycles")
    # 24000 acc / (400 MHz * 1.0 s) = 6.0e-5 requests -- a MEAN, and on the
    # hardware frame. The value is small because the fixture's counters are
    # toy-sized; what is pinned is the formula and the frame.
    check(abs(d["outstanding_mean"] - 24000 / (400e6 * 1.0)) < 1e-12,
          "mean outstanding is the AXI integral over the hardware frame, a MEAN")
    check(d["outstanding_max"] == 40.0 and d["outstanding_max"] != d["outstanding_mean"],
          "the watermark is not the mean")
    check(abs(d["host_tor_residency_ns"] - 1000.0) < 1e-6,
          "TOR RESIDENCY is occ/inserts/clock in ns -- a different quantity")
    check(d["host_source"] == "dram", "one iMC read per op is DRAM-served")
    check(hw_seconds(notes) == 1.0,
          "the seconds come from the hw_s NOTE, not from a regex over the report")
    check(abs(d["boundary_overhead_frac"] - (0.01 / 1.01)) < 1e-9,
          "boundary overhead is the wall minus the hardware frame, over the wall")
    dwr = derive(dict(notes, imc_cas_wr="300"), 1.0, 600, "offered", 40)
    check(abs(dwr["imc_cas_wr_per_op"] - 0.5) < 1e-9,
          "the iMC WRITE ratio is derived from the raw count, not left empty")
    check(derive(notes, 1.0, 600, "offered", 40)["imc_cas_wr_per_op"] is None,
          "no raw write count means NA, not 0")
    check(classify_source(0.02) == "cache" and classify_source(0.5) == "mixed"
          and classify_source(None) == "unverified", "source witness classes")
    check(abs(d["host_tor_mean_entries"] - 2300000 / (2.3e9 * 1.0)) < 1e-12,
          "TOR mean entries divide by the CHA clock and the HARDWARE frame")
    check(abs(d["outstanding_mean"] - 24000 / (400e6 * 1.0)) < 1e-9,
          "mean outstanding is the AXI integral over the HARDWARE frame")
    lowd = derive(dict(notes, wall_s="20.0"), 1.0, 600, "offered", 40)
    check(lowd["host_tor_mean_entries"] == d["host_tor_mean_entries"]
          and lowd["outstanding_mean"] == d["outstanding_mean"],
          "occupancy is on the HARDWARE frame, so a slower host re-queue "
          "cannot change it")
    okl, fll = gates(notes, lowd, 1.0, 600, "offered", 40)
    check(okl and any("burst_duty" in f for f in fll),
          "low duty flags 'burst, not steady state'; it does not blank the row")
    check(d["window_blocked_frac"] == 0.0,
          "with no limiter nothing can be window-blocked -- a measured 0")
    dw = derive(notes, 1.0, 600, axis="window", rung=8)
    check(dw.get("window_blocked_frac") is None,
          "on the window axis a missing counter is NA, never 0")

    ok, fl = gates(notes, d, 1.0, 600, "offered", 40)
    check(ok and any(f.startswith("G_LIMIT:na") for f in fl),
          "an offered cell is valid and says the limiter gate is N/A")
    bad = dict(notes); bad["bstat_inflight_underflow"] = "1"
    ok2, fl2 = gates(bad, d, 1.0, 600, "offered", 40)
    check((not ok2) and any("underflow" in f for f in fl2),
          "a sticky underflow voids the cell")
    ok3, _ = gates(notes, d, 1.0, 0, "offered", 40)
    check(not ok3, "a cell that completed no ops is not a measurement")

    # matrix shape
    cells = build_matrix(["s1dram"], ["rd_nc", "rd_shared"], [("1MB", 1 << 20)],
                         (5, 10), reps=2, axis="offered", seed=1)
    per_rep = len(cells) // 2
    check(len(cells) % 2 == 0, "reps are equal")
    # 2 bracketing anchors (both ops[0]) + one U per op inside the block.
    check(sum(1 for c in cells[:per_rep] if c["rung"] == "U") == 2 + 2,
          "two bracketing anchors, plus one unbounded point per op")
    check(cells[0]["rung"] == "U" and cells[per_rep - 1]["rung"] == "U"
          and cells[0]["op"] == cells[per_rep - 1]["op"],
          "the two bracketing anchors are the SAME op, so a difference "
          "between them means the block drifted")
    check(sum(1 for c in cells[:per_rep] if c["rung"] == "S") == 2,
          "each block has one serialize anchor per op")

    c2 = build_matrix(["s1dram"], ["rd_nc"], [("1MB", 1 << 20)], (1, 2),
                      reps=1, axis="window", seed=1)
    check(not any(c["rung"] == "S" for c in c2),
          "the window axis has no serialize anchor -- N=1 is a real rung")
    # U is a COLUMN, not only a drift check: every op must have one, or the
    # unbounded strip of the figure carries one curve out of three.
    c3 = build_matrix(["s1dram"], ["rd_nc", "rd_shared"], [("1MB", 1 << 20)],
                      (5, 10), reps=1, axis="offered", seed=1)
    for opn in ("rd_nc", "rd_shared"):
        check(any(c["op"] == opn and c["rung"] == "U" for c in c3),
              f"{opn} has an unbounded point of its own")

    for f in fails:
        print(f"FAIL  {f}")
    print(f"selftest: {'PASS' if not fails else str(len(fails)) + ' FAILURES'}")
    return 1 if fails else 0


# ------------------------------------------------------------------ #
# main                                                                #
# ------------------------------------------------------------------ #

def run_cell(c, out, axis, budget, csv_path, dry, target_s=TARGET_STREAM_S):
    ws = c["ws_bytes"]
    key = (c["row"], c["op"], c["ws_name"])
    exp = budget.get(key, 200.0)
    rung = c["rung"]
    if axis == "offered" and rung not in ("U", "S"):
        exp = min(float(rung), exp)
    if rung == "S":
        exp = min(exp, 10.0)      # one outstanding per engine is slow by design
    loops = loops_for(ws, exp, target_s)
    case = (f"win.{c['row']}.{c['op']}.{c['ws_name']}."
            f"{rung_label(rung)}.r{c['rep']}")
    tag = f"device_admission.window.{axis}"
    cmd = build_cmd(c["row"], c["op"], ws, rung, loops, csv_path, case, tag,
                    axis=axis)
    if dry:
        print("  " + " ".join(shlex.quote(x) for x in cmd))
        return None, loops, cmd
    t0 = time.time()
    try:
        r = subprocess.run(cmd, capture_output=True, text=True,
                           timeout=CELL_TIMEOUT_S)
    except subprocess.TimeoutExpired:
        return {"rc": 124, "stdout": "", "stderr": "timeout",
                "wall_s": time.time() - t0}, loops, cmd
    return {"rc": r.returncode, "stdout": r.stdout, "stderr": r.stderr,
            "wall_s": time.time() - t0}, loops, cmd


def hw_seconds(notes):
    """The stream's HARDWARE seconds, from bw_run's own `hw_s` note.

    THE HARDWARE FRAME, NOT THE WALL. `hw_s` is the engine's busy time from the
    task cycle counters; `wall_s` adds the host's requeue gaps between tasks.
    Throughput and the host PMON window both belong to the hardware frame --
    bw_run's WORK and IDLE brackets are the same length by construction -- so
    mixing in the wall would divide a measured count by a longer window and
    quietly under-report every occupancy.

    Read from the notes rather than scraped from the report: the report prints
    it inside a composed line ("hw frame : 3.1 s busy -> ..."), and a regex
    over prose is one reformat away from returning None for every cell, which
    is exactly how the first smoke produced 29 gate failures.
    """
    return fnum(notes, "hw_s")


def report_field(stdout, name):
    for line in stdout.splitlines():
        m = re.match(rf"^\s*{re.escape(name)}\s*:\s*(.+?)\s*$", line)
        if m:
            return m.group(1)
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--axis", choices=("offered", "window"), default="offered",
                    help="offered = TGEN_RATE ladder (runs on the 2026-08-22 "
                         "bitstream); window = the ds's TGEN_WINDOW_CTRL "
                         "ladder (needs the limiter bitstream)")
    ap.add_argument("--rows", default="s1dram,s0dram")
    ap.add_argument("--family", choices=("read", "write"), default="read")
    ap.add_argument("--ops", default="",
                    help="comma list restricting the ops, e.g. "
                         "'rd_owned,rd_nc'. Same purpose as --rungs: fill in "
                         "cells a previous campaign missed.")
    ap.add_argument("--ws", default="main",
                    help="main | control | all | a comma list of names")
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--seed", type=int, default=20260908)
    ap.add_argument("--bdf", default=BDF)
    ap.add_argument("--label", default="")
    ap.add_argument("--clear-s", type=float, default=120.0)
    ap.add_argument("--rungs", default="",
                    help="comma list restricting the ladder, e.g. 'U' or "
                         "'U,S' or '160,320'. Used to fill in cells a previous "
                         "campaign missed without re-running the whole matrix; "
                         "the reducer takes the union of the two result.csv "
                         "files, so the supplement must use the SAME actor "
                         "binary and the same construction.")
    ap.add_argument("--no-pilot", action="store_true",
                    help="skip the rate-calibration pass and use the built-in "
                         "budget guesses (a short cell is the cost)")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()

    if a.selftest:
        return selftest()

    ops = [n for n, _ in (OPS_READ if a.family == "read" else OPS_WRITE)]
    if a.ops:
        want_ops = [o.strip() for o in a.ops.split(",") if o.strip()]
        bad = [o for o in want_ops if o not in ops]
        if bad:
            print(f"REFUSED: unknown op(s) {bad} for family {a.family}",
                  file=sys.stderr)
            return 1
        ops = want_ops
    rows = [r for r in a.rows.split(",") if r]
    for r in rows:
        if r not in ROWS:
            print(f"REFUSED: unknown row {r}", file=sys.stderr)
            return 1
    if a.ws == "main":
        ws_list = list(WS_MAIN)
    elif a.ws == "control":
        ws_list = list(WS_CONTROL)
    elif a.ws == "all":
        ws_list = list(WS_MAIN) + list(WS_CONTROL)
    else:
        want = set(a.ws.split(","))
        ws_list = [w for w in (list(WS_MAIN) + list(WS_CONTROL)) if w[0] in want]
        if len(ws_list) != len(want):
            print(f"REFUSED: unknown working set in {a.ws}", file=sys.stderr)
            return 1

    ladder = WINDOW_LADDER if a.axis == "window" else OFFERED_LADDER
    cells = build_matrix(rows, ops, ws_list, ladder, a.reps, a.axis, a.seed)
    if a.rungs:
        want = {r.strip() for r in a.rungs.split(",") if r.strip()}
        cells = [c for c in cells if str(c["rung"]) in want]
        if not cells:
            print(f"REFUSED: --rungs {a.rungs} selects no cell", file=sys.stderr)
            return 1
        # De-duplicate: the block anchors repeat ops[0] at U twice per block,
        # which is what the drift check wants inside a full campaign but is
        # just a wasted cell in a supplement.
        seen, uniq = set(), []
        for c in cells:
            k = (c["rep"], c["row"], c["ws_name"], c["op"], c["rung"])
            if k in seen:
                continue
            seen.add(k)
            uniq.append(c)
        cells = uniq

    cap = window_capability(a.bdf)
    if a.axis == "window" and not cap.get("magic_ok"):
        print("REFUSED: --axis window needs a bitstream with the AXI outstanding\n"
              f"         limiter. TGEN_WINDOW_CAP reads {cap.get('cap_raw')} "
              f"(bitstream {cap.get('bitstream_timestamp')}), so this image has\n"
              "         none: every --max-outstanding would be silently dropped and\n"
              "         the run would file unbounded cells under capped names.\n"
              "         Build and load the limiter bitstream, or use --axis offered.",
              file=sys.stderr)
        return 2

    if a.dry_run:
        print(f"=== device_admission window, axis={a.axis} ===")
        print(f"rows={rows} ops={ops} ws={[w[0] for w in ws_list]} "
              f"ladder={ladder} reps={a.reps}")
        print(f"cells={len(cells)}   window capability: {cap}")
        for c in cells[:8]:
            run_cell(c, None, a.axis, {}, "/tmp/dry.csv", True)
        print(f"  ... ({len(cells)} cells total)")
        return 0

    if os.geteuid() != 0:
        print("REFUSED: needs root (MMIO via sysfs, hugepages, mlock, MSR, "
              "uncore PMON). Re-run under sudo.", file=sys.stderr)
        return 1
    if not os.path.exists(BW_RUN):
        print(f"REFUSED: {BW_RUN} is not built (make bw_run)", file=sys.stderr)
        return 1

    stamp = datetime.now(timezone.utc).strftime("%Y%m%d_%H%M")
    rid = stamp + (f"_{a.label}" if a.label else "")
    out = os.path.join(LOGDIR, rid)
    os.makedirs(os.path.join(out, "raw"), exist_ok=True)
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)

    lock = open(RIGLOCK, "a")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        print(f"[rig] another run holds {RIGLOCK} -- waiting")
        fcntl.flock(lock, fcntl.LOCK_EX)
    lock.write(f"{os.getpid()} device_admission "
               f"{datetime.now(timezone.utc).isoformat()}\n")
    lock.flush()
    print(f"[rig] lock acquired (pid {os.getpid()})")
    wait_clear(a.clear_s)

    msr_1a4 = msr_read("0x1a4")
    msr_620 = msr_read("0x620")
    unfrozen = unfreeze_uncore()
    bar = enable_bar(a.bdf)
    print(f"[msr] 0x1a4 as-found {msr_1a4} (device-only run, never written)")
    print(f"[msr] 0x620 (uncore ratio) {msr_620}; 0x2ff0 cleared on {unfrozen}")
    print(f"[bar] COMMAND -> {bar}")
    print(f"[fpga] {cap}")

    manifest = {
        "experiment": "device_admission",
        "sub_experiment": "window",
        "schema_version": SCHEMA,
        "design_spec": "doc/specs/2026-09-08-device-outstanding-window-ds.zh.md",
        "execution_sheet": "doc/specs/2026-09-08-device-admission-plan.zh.md",
        "run_id": rid,
        "started_utc": datetime.now(timezone.utc).isoformat(),
        "git_sha": sh(["git", "-C", REPO, "rev-parse", "HEAD"]).stdout.strip(),
        "git_dirty": bool(sh(["git", "-C", REPO, "status", "--porcelain"]).stdout.strip()),
        "argv": sys.argv,
        "concurrency_axis": a.axis,
        "axis_note": (
            "offered = TGEN_RATE offered-load cap; outstanding is MEASURED, "
            "not controlled. The ds's window axis needs TGEN_WINDOW_CTRL, "
            "which this bitstream does not implement."
            if a.axis == "offered" else
            "window = TGEN_WINDOW_CTRL global AXI outstanding cap"),
        "window_capability": cap,
        "bdf": a.bdf,
        "pcie_command": bar,
        "pld_clock_hz": PLD_CLOCK_HZ,
        "cha_clock_hz": CHA_CLOCK_HZ,
        "interface_gbps": INTERFACE_GBPS,
        "msr_1a4_before_run": msr_1a4,
        "msr_620_uncore_ratio": msr_620,
        "msr_2ff0_unfrozen_cpus": unfrozen,
        "rig_lock": RIGLOCK,
        "rows": rows, "ops": ops, "reps": a.reps, "seed": a.seed,
        "ladder": list(ladder),
        "ws": [{"name": n, "bytes": b} for n, b in ws_list],
        "alloc_bytes_max": ALLOC_BYTES,
        "alloc_floor_bytes": ALLOC_FLOOR_BYTES, "hp": HP, "setup": SETUP,
        "ports": PORTS, "max_times": MAX_TIMES,
        "pmon_group": PMON_GROUP,
        "target_stream_s": TARGET_STREAM_S,
        "bw_run_sha256": sh(["sha256sum", BW_RUN]).stdout.split()[0]
                         if os.path.exists(BW_RUN) else "",
        "cells": [],
    }

    bw_csv = os.path.join(out, "raw", "bw.csv")
    csvp = os.path.join(out, "result.csv")
    fcsv = open(csvp, "w")
    fcsv.write(",".join(CSV_COLUMNS) + "\n")
    fcsv.flush()

    # ---- phase 0: calibrate the per-cell loop count ----------------------
    budget = {}
    if not a.no_pilot:
        print("[pilot] measuring the unpaced rate of every (row, op, ws) so the "
              "loop count lands near the target stream length")
        for row in rows:
            for op in ops:
                for ws_name, ws_bytes in ws_list:
                    c = {"rep": 0, "row": row, "op": op, "ws_name": ws_name,
                         "ws_bytes": ws_bytes, "rung": "U"}
                    key = (row, op, ws_name)
                    budget[key] = 400.0
                    res, loops, cmd = run_cell(
                        c, out, a.axis, budget,
                        os.path.join(out, "raw", "pilot.csv"), False,
                        target_s=PILOT_STREAM_S)
                    mops = None
                    if res and res["rc"] == 0:
                        n = parse_notes(res["stdout"])
                        secs = hw_seconds(n)
                        ops_done = fnum(n, "bstat_ops_done")
                        if secs and ops_done:
                            mops = ops_done / secs / 1e6
                    budget[key] = mops if mops else 200.0
                    print(f"[pilot] {row:8s} {op:10s} {ws_name:6s} "
                          f"-> {budget[key]:8.1f} Mops/s  ({loops} loops, "
                          f"rc={res['rc'] if res else '-'})")
        manifest["pilot_budget_mops"] = {"/".join(k): v for k, v in budget.items()}

    # ---- phase 1: the matrix ---------------------------------------------
    t_start = time.time()
    nvalid = 0
    seen_ids = {}
    for i, c in enumerate(cells, 1):
        res, loops, cmd = run_cell(c, out, a.axis, budget, bw_csv, False)
        n = parse_notes(res["stdout"]) if res["rc"] == 0 else {}
        secs = hw_seconds(n) if n else None
        ops_done = fnum(n, "bstat_ops_done")
        completed = int(ops_done) if ops_done else 0
        d = derive(n, secs, completed, a.axis, c["rung"]) if n else {}
        ok, flags = gates(n, d, secs, completed, a.axis, c["rung"])
        if res["rc"] != 0:
            ok = False
            flags.append(f"G_RUN:rc{res['rc']}")

        cell_id = (f"{c['row']}.{c['op']}.{c['ws_name']}."
                   f"{rung_label(c['rung'])}.r{c['rep']}")
        # A BLOCK IS BRACKETED BY TWO UNBOUNDED ANCHORS OF THE SAME OP, so two
        # cells in one run legitimately share every naming key. Without a
        # suffix they also share a raw/ file and the second silently overwrote
        # the first -- the CSV kept both rows, but only one of them could still
        # be traced back to its report. Measured 2026-09-08: 30 such pairs in
        # an 870-cell run, all of them genuinely different measurements.
        seen_ids[cell_id] = seen_ids.get(cell_id, 0) + 1
        if seen_ids[cell_id] > 1:
            cell_id = f"{cell_id}.dup{seen_ids[cell_id]}"
        raw_path = os.path.join("raw", cell_id + ".txt")
        with open(os.path.join(out, raw_path), "w") as f:
            f.write("### cmd\n" + " ".join(shlex.quote(x) for x in cmd) + "\n")
            f.write(f"### rc {res['rc']}  wall {res['wall_s']:.3f}s\n")
            f.write("### stdout\n" + res["stdout"])
            f.write("### stderr\n" + res["stderr"])

        rec = {
            "schema_version": SCHEMA, "run_id": rid, "cell_id": cell_id,
            "experiment": "window", "row": c["row"], "op": c["op"],
            "hint": dict(OPS_READ + OPS_WRITE)[c["op"]][2],
            "ports": PORTS, "window_scope": "global",
            "window_bytes": c["ws_bytes"],
            "alloc_bytes": max(int(c["ws_bytes"]), ALLOC_FLOOR_BYTES),
            "max_outstanding": (c["rung"] if a.axis == "window"
                                and c["rung"] not in ("U", "S") else
                                (0 if a.axis == "window" else "")),
            "regime": "steady", "rep": c["rep"], "phase": "whole",
            "counter_group": "prq_occ",
            "axi_hz": int(PLD_CLOCK_HZ), "cha_hz": int(CHA_CLOCK_HZ),
            "issued_ops": fnum(n, "bstat_ops_done"),
            "completed_ops": completed or "",
            "valid": 1 if ok else 0,
            "gate_flags": "|".join(flags),
            "raw_path": raw_path,
            "concurrency_axis": a.axis,
            "rung_mops": ("" if c["rung"] in ("U", "S") else
                          (c["rung"] if a.axis == "offered" else "")),
            "serialize": 1 if c["rung"] == "S" else 0,
        }
        rec.update({k: v for k, v in d.items() if k in CSV_COLUMNS})
        fcsv.write(",".join("" if rec.get(k) is None else str(rec.get(k, ""))
                            for k in CSV_COLUMNS) + "\n")
        fcsv.flush()
        manifest["cells"].append({"cell": c, "cell_id": cell_id,
                                  "loops": loops, "rc": res["rc"],
                                  "wall_s": round(res["wall_s"], 3),
                                  "valid": bool(ok), "gates": flags})
        nvalid += 1 if ok else 0
        el = time.time() - t_start
        eta = el / i * (len(cells) - i)
        print(f"[{i:4d}/{len(cells)}] {cell_id:46s} "
              f"{(d.get('achieved_gb_s') or 0):6.2f} GB/s  "
              f"O={(d.get('outstanding_mean') or 0):7.2f}  "
              f"tor={(d.get('host_tor_mean_entries') or 0):6.2f}  "
              f"stall={(d.get('ip_backpressure_frac') or 0) * 100:5.1f}%  "
              f"{'ok' if ok else 'GATE:' + ','.join(flags)}  "
              f"eta {eta / 60:.0f}m")

        with open(os.path.join(out, "manifest.json"), "w") as f:
            json.dump(manifest, f, indent=1)

    fcsv.close()
    manifest["finished_utc"] = datetime.now(timezone.utc).isoformat()
    manifest["elapsed_s"] = round(time.time() - t_start, 1)
    manifest["valid_cells"] = nvalid
    with open(os.path.join(out, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=1)
    print(f"\n[done] {nvalid}/{len(cells)} valid cells in "
          f"{manifest['elapsed_s'] / 60:.1f} min -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
