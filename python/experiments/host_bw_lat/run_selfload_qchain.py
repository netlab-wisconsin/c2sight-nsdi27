#!/usr/bin/env python3
"""
File: python/experiments/host_bw_lat/run_selfload_qchain.py
Author: Peichen Guo

THE QUEUE-CHAIN CENSUS, driven end to end.
Design spec (methodology authority):
    doc/specs/2026-09-04-selfload-queue-chain-ds.zh.md   (part 1 = the ds,
                                                          part 2 = the plan)
Twin (its section 2, 3, 5.2 and 9 are used verbatim):
    doc/specs/2026-09-03-host-selfload-threads-ds.zh.md
Results:
    doc/opened_issues/host_selfload/queue_chain.md

WHAT IT RUNS.  bin/host_bw_lat_probe --threads, on the SIX points the thread
ladder already drew (P2 and P4, each `rd` and `nt`, three rungs apiece) plus
N = 0 on every curve and N = 8 on P2 `nt`.  At each point it measures the mean
residency of EVERY queue between the probe core and the iMC that has an
occupancy + inserts event pair, one queue per run, and the reducer lays them
end to end against the probe's p50.  The deliverable is `gap_ns` -- how much of
the p50 the visible queues do not account for -- and which side of the chain it
sits on.  A second probe (--probe-op-burst) times k unfenced streaming stores
with rdtscp to get the NT store's core-side lifetime, which no counter has.

WHY A SECOND RUNNER AND NOT A FLAG ON run_selfload_ladder.py.  The ladder
sweeps thirteen rungs x one counter group; this sweeps four or five rungs x
twelve counter groups x a perf-side event set per run.  The two campaigns share
the probe and the rig discipline, nothing else -- and the ladder's runs are the
data this one is checked against, so its script must stay exactly as it was
when it took them.  Nothing here imports it (ds part 2 Task 5 step 1).

DANGEROUS ACTIONS THIS SCRIPT OWNS (ds part 1 section 9, twin items 1-11 plus
this document's 12-19):
  1. The box has ONE rig.  A tenant census plus an flock on the shared lock,
     and the lock file is opened in APPEND mode -- it carries a hand-written
     history that a "w" open would destroy.  Unlike the ladder this script
     REFUSES on a busy box instead of waiting, because a queue census that
     starts behind another campaign's tail measures that campaign.
  2. The prefetchers.  The probe brackets MSR 0x1a4 itself; this script records
     it before and after and SHOUTS if the two differ.
  3. The 1 GiB hugepage.  The probe borrows ONE and returns it.  This script
     never touches nr_hugepages -- the device walker draws from the same pool.
  4. The CHA table is per boot.  The probe records map_sha and boot_id; this
     script refuses to start if --map-in does not exist.
  19. The burst probe may not write a family line twice inside one window.
     That is a WINDOW LENGTH, computed here from the family size (see
     burst_window_s) rather than left to gate G-burst to notice afterwards.

Usage:
    sudo python3 python/experiments/host_bw_lat/run_selfload_qchain.py --phase0
    sudo python3 python/experiments/host_bw_lat/run_selfload_qchain.py
    python3  python/experiments/host_bw_lat/run_selfload_qchain.py --selftest
"""

import argparse
import csv
import fcntl
import importlib.util
import json
import os
import re
import signal
import statistics
import subprocess
import sys
import time
from datetime import datetime, timezone

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
BIN = os.path.join(REPO, "bin", "host_bw_lat_probe")
LOGDIR = os.path.join(REPO, "log", "host_bw_lat")
# The SHARED lock, not a per-experiment one: the thing being locked is the box.
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")
REDUCER = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                       "reduce_selfload_qchain.py")

# The measured PA->CHA table.  Valid for ONE boot; the probe records its digest
# and this boot's id in every manifest, and doc/opened_issues/imc_pa_mapping
# says how to re-measure it after a reboot.
DEFAULT_MAP = os.path.join(
    REPO, "log", "addr_map", "nail_mnode3_final_20260822_034525",
    "addr_map.txt")

# ---------------------------------------------------------------- the matrix
# ds part 1 section 4.1.  These are NOT a ladder: they are the three points the
# threads variant picked on each curve
# (doc/writing/plots/_archive/path1/queue_bar/data/segments_path{2,4}_threads.csv), plus
# N = 0 as the unloaded control, plus N = 8 on P2 `nt` -- the rung between the
# gap appearing and the curve going flat.  They are inputs, written down here,
# so a re-run measures the same points as the bars it is explaining.
THREADS = {("rd", "s1mem"): "0,10,16,31", ("nt", "s1mem"): "0,4,6,8,31",
           ("rd", "s0mem"): "0,10,12,31", ("nt", "s0mem"): "0,3,6,31"}
POINT = {("rd", "s1mem"): ["parked", "bottom", "middle", "top"],
         ("nt", "s1mem"): ["parked", "bottom", "middle", "plateau", "top"],
         ("rd", "s0mem"): ["parked", "bottom", "middle", "top"],
         ("nt", "s0mem"): ["parked", "bottom", "middle", "top"]}
# The timed opcode's TOR class window, per kernel.  P2_RUNS spells it `class`
# and census_runs() resolves it -- one kernel must never carry another's class
# window (the ladder's selftest learned that the hard way).
CLASS = {"rd": "tor_drd", "nt": "tor_wcilf"}

# ds part 1 section 4.2.  ONE CHA group per run (an occupancy event can only
# sit in counter 0), and the perf-side M2M set RIDES on that run: the two PMUs
# are independent, so pairing them costs nothing and halves the wall clock.
# The pairing is 1:1 and fixed, so every M2M set appears twice per arm and the
# two appearances are each other's repeat (ds part 1 section 11 item 5).
P2_RUNS = [("occ", "dir"), ("ingress", "tracker"), ("class", "wr_posted"),
           ("cms_rx_ad", "wr_nonposted"), ("cms_rx_bl", "rxc_wpqcrd"),
           ("cms_tx_h_ad", "tracker"), ("cms_tx_v_ad", "wr_posted"),
           ("cms_tx_h_bl", "wr_nonposted"), ("cms_tx_v_bl", "rxc_wpqcrd"),
           ("cms_crd", "dir")]
# P4 adds the home socket's two TOR queues; P2 has no remote hop and must not
# carry them.
P4_EXTRA = [("torq_remote", "dir"), ("torq_wbq", "tracker")]
# The M3UPI / UPI sets, in chain order, dealt onto the P4 runs: run i takes
# UPI_SETS[i % 6], so runs 1-6 walk the chain once and runs 7-12 repeat it.
# `m3_cms_home` programs CMS events on the M3UPI box and MAY NOT share an
# instance with a non-CMS M3UPI set (manual p292, ds section 9 item 14) -- one
# --upi-set per run is what keeps that true.
UPI_SETS = ["m3_rxc", "m3_flq_ad", "m3_flq_bl_wb", "m3_flq_bl_ncb", "upi_ll",
            "m3_cms_home"]
# The probe core's and the pressure cores' core-PMU event set, per kernel.
# `rd` gets the offcore outstanding/inserts pair (a residency); `nt` gets the
# store set, which is a COUNT plus two blocked-cycle witnesses, because Golden
# Cove publishes no outstanding event for a streaming store (ds section 5.1
# row 1').
VCORE = {"rd": "offcore", "nt": "store"}
# The burst probe's k list (ds section 4.1).  It must straddle the knee: the
# knee is the core's WC-buffer count, expected in the low teens, and a knee at
# either end of the list is not a measurement (gate G-burst).
BURST_K = "1,2,4,8,12,16,20,24,32,48,64"

# THE PHASE-0 TOP-RUNG BANDWIDTH, GiB/s, per (kernel, arm) -- copied from
# run_selfload_ladder.py's CEILING, which the thread ladder's phase 0 measured
# on 2026-09-03 (log/host_bw_lat/selfload_*_s1mem_20260903_204710_p0_occ).
# It arms the top-rung half of gate G-press, and it is the reference ds section
# 4.4 question 6 compares this campaign's N = 31 rung against: opening perf
# counters on all 31 pressure cores (ds section 9 item 17) must not move the
# bandwidth they deliver.  P4 is deliberately absent -- the ladder ran phase 0
# on P2 only, so a P4 entry here would be a guess and a wrong gate rejects good
# cells.
CEILING = {
    ("rd", "s1mem"): 125.55,
    ("nt", "s1mem"): 101.56,
}

# The ds's kernel names are the vocabulary; the probe's --pressure-dir spelling
# predates them and `wr` is the ds's `nt`.  Translated in exactly one place.
PRESS_DIR = {"rd": "rd", "nt": "wr"}
MEMNODE = {"s1mem": 1, "s0mem": 0}
PATHNAME = {"s1mem": "P2 (S1 cores -> S1 DRAM)",
            "s0mem": "P4 (S1 cores -> S0 DRAM)"}
KERNELS = ["rd", "nt"]          # ds part 1 header: the `wb` kernel is not here
ARMS = ["s1mem", "s0mem"]

# ps(1) truncates comm to 15 characters; these are the truncated names of every
# binary that owns the rig (ds section 9 danger 1) plus this probe itself.
RIG_BINS = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test"
    r"|walker_probe|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat"
    r"|sf_evict_ack_pr|sf_knee_lifetim|hitme_s1_batch_|hitme_bwlat_pro"
    r"|cha_imc_bottlen|imc_pa_map_prob|dram_bwlat_prob|dram_rw_bwlat_p"
    r"|rsf_ws_bwlat_pr|osb_upi_bwlat_p)$"
)

# ------------------------------------------------------- the burst constraint
# ds section 9 item 19.  One burst writes k DISTINCT family lines and the
# cursor never turns back inside a window, so a window may not deliver more
# lines than the family holds: bursts * k <= family_lines.
#
# WHO ENFORCES IT: THE PROBE, BY COUNTING BURSTS, NOT THIS SCRIPT BY SHORTENING
# THE WINDOW.  The ds asks the runner to size the window, and that cannot be
# done: the bound is ~2.10 ms (see below) while host_bw_lat_probe refuses
# `window_s <= 0.1`, a 48x gap no family this probe can build closes -- and
# one --sample-window-s could not be right for every k anyway, because the
# budget falls by the same factor k rises and the ds's list spans 64x.  So the
# probe caps the CO-RUN window at family_lines / k BURSTS
# (`hbl_burst_plan()`), goes quiet for the rest of it, and counts any wrap
# into `burst_family_wraps`.  The window keeps its ordinary length, the
# pressure runs through all of it, and no family line is written twice.
#
# What is left for this script is to SAY what that costs, per k, before the
# campaign starts: at the largest k the budget is thinnest, and a k list whose
# top entry leaves too few bursts to fit a distribution is a run worth not
# starting.  The probe prints the same table and warns below 512 bursts.
#
# THE FAMILY IS 2^19 LINES AND CANNOT BE BIGGER.  The probe walks ONE 1 GiB
# hugepage (2^24 lines) and keeps the members that land on one of the socket's
# 32 CHAs, so a full family is 2^24 / 32 = 2^19 lines = 32 MiB.  The probe
# REFUSES m < 17.  --family-lines exists to lower this after reading the
# probe's `[family] cha N: m=...` line, never to raise it on a hunch.
FAMILY_LINES_DEFAULT = 1 << 19
# Below this many bursts a window's histogram is too thin to read a median
# from with any confidence.  Matches the probe's own warning threshold.
BURST_MIN_PER_WINDOW = 512
# The FLOOR on what one burst line can cost, in ns.  Two 32 B streaming stores
# retire in a couple of core cycles, but a burst can only advance as fast as
# the WC buffers drain, and one core's sustained NT-store stream on this box
# has never exceeded single-digit GB/s.  4.0 ns/line is 16 GB/s -- below
# anything one core has delivered here, so an error can only make the window
# SHORTER than it needed to be, which is the safe direction.
BURST_LINE_NS_FLOOR = 4.0
# host_bw_lat_probe.c REFUSES `window_s <= 0.1`.  The bound above lands far
# below that (see the REFUSED message in main), so this is checked, reported
# and never quietly rounded up.
PROBE_WINDOW_FLOOR_S = 0.1

# Uncore clock, GHz.  MSR 0x620 pins the ratio at 0x17; the same constant is
# reduce_selfload_ladder.py's `U` and the new reducer's.  Only phase 0's
# printed answers use it here -- the reducer owns every number that ships.
U_GHZ = 2.3


# ------------------------------------------------------------------ rig
def tenants():
    """Every process whose truncated comm is a known rig binary."""
    out = subprocess.run(["ps", "-eo", "pid=,comm="], capture_output=True,
                         text=True).stdout
    hits = []
    for line in out.splitlines():
        parts = line.split(None, 1)
        if len(parts) == 2 and RIG_BINS.match(parts[1].strip()):
            hits.append(line.strip())
    return hits


def wait_clear(clear_s, poll_s=5.0, verbose=True):
    """Wait until no rig binary has been seen for @clear_s seconds.

    Only --wait-rig asks for this.  The default is to refuse, because a queue
    census that starts while another campaign is draining measures the drain."""
    clear = 0.0
    waited = 0.0
    while True:
        t = tenants()
        if t:
            if verbose and clear > 0:
                print(f"[rig] busy again after {clear:.0f}s clear: {t}")
            clear = 0.0
        else:
            clear += poll_s
            if clear >= clear_s:
                if verbose:
                    print(f"[rig] clear for {clear:.0f}s -- taking it")
                return
        time.sleep(poll_s)
        waited += poll_s
        if verbose and waited % 300 == 0:
            print(f"[rig] still waiting, {waited:.0f}s")


def csv_rows(out):
    """Data rows in a run's result.csv, header excluded. 0 = the probe wrote
    nothing, which is what a REFUSED run looks like from the outside."""
    p = os.path.join(out, "result.csv")
    if not os.path.exists(p):
        return 0
    try:
        with open(p) as fh:
            return max(0, sum(1 for _ in fh) - 1)
    except OSError:
        return 0


def msr_1a4():
    """The prefetcher MSR, as found. Bracket the campaign with it."""
    try:
        out = subprocess.run(["rdmsr", "-a", "0x1a4"], capture_output=True,
                             text=True).stdout
        return sorted(set(x.strip() for x in out.split() if x.strip()))
    except FileNotFoundError:
        return []


def m3_cms_home_available():
    """ds part 2 Task 4 step 2.  The M3UPI box may not publish the CMS events
    at all; the manual documents the extra select bits for M2M and says nothing
    about M3UPI.  Read the inserts event once on an idle box: a non-zero count
    is the only evidence that the encoding does something.  Returns
    (True|False, the raw perf line) so the verdict lands in runner.json."""
    ev = "uncore_m3upi/event=0xa1,umask=0x44/"
    try:
        r = subprocess.run(["perf", "stat", "-e", ev, "-a", "-x,", "sleep", "1"],
                           capture_output=True, text=True)
    except FileNotFoundError:
        return False, "perf not found"
    # `-x,` puts the count first on every data line.  A box that does not
    # publish the event prints `<not supported>` or `<not counted>` there, and
    # a box that publishes it but never sees traffic prints 0 -- neither is
    # evidence that the encoding does anything, so only a positive count is.
    txt = (r.stderr or "") + (r.stdout or "")
    for line in txt.splitlines():
        v = line.split(",")[0].strip()
        if v.replace(".", "", 1).isdigit() and float(v) > 0.0:
            return True, line.strip()
    last = txt.strip().splitlines()
    return False, last[-1] if last else "no output"


# ------------------------------------------------------------- the run list
def census_runs(kernel, arm, m3_cms_home=True):
    """The (cha_group, m2m_set, upi_set) triples for one (kernel, arm).

    ds part 1 section 4.2: P2 is P2_RUNS, P4 is P2_RUNS + P4_EXTRA, and on P4
    run i additionally carries UPI_SETS[i % 6].  `class` is resolved to this
    kernel's TOR class window here, once."""
    runs = list(P2_RUNS) if arm == "s1mem" else list(P2_RUNS) + list(P4_EXTRA)
    out = []
    for i, (grp, m2m) in enumerate(runs):
        if grp == "class":
            grp = CLASS[kernel]
        if arm == "s0mem":
            upi = UPI_SETS[i % len(UPI_SETS)]
            # ds part 2 Task 5 step 2: if the phase-0 perf probe said the CMS
            # events are not published on this box's M3UPI, the run still
            # happens -- with no UPI handle -- and runner.json says why.
            if upi == "m3_cms_home" and not m3_cms_home:
                upi = "none"
        else:
            upi = "none"          # P2 never leaves the socket
        out.append((grp, m2m, upi))
    return out


def run_dir(kernel, arm, stamp, group, phase0):
    """ds part 1 section 7.1.  The p0 marker is an INFIX so a phase-0 directory
    sorts beside its phase-1 siblings instead of into a family of its own.  The
    directory is keyed by the CHA group because that is what the reducer joins
    on; the M2M / UPI set rides along and is read out of the CSV."""
    tag = "p0_" if phase0 else ""
    return os.path.join(LOGDIR, f"qchain_{kernel}_{arm}_{stamp}_{tag}{group}")


def burst_dir(arm, stamp, phase0):
    """ds part 1 section 7.1.  The burst probe has one run per arm and no CHA
    group to name it by, so here the p0 marker is a SUFFIX."""
    tag = "_p0" if phase0 else ""
    return os.path.join(LOGDIR, f"qchain_burst_nt_{arm}_{stamp}{tag}")


def burst_window_s(family_lines, ks, floor_ns=BURST_LINE_NS_FLOOR):
    """The longest co_run window in which the burst probe cannot write a family
    line twice (ds section 9 item 19).

    lines delivered <= window_s / floor_ns, and the burst that is in flight
    when the window closes writes up to max(k) more, so

        window_s = (family_lines - max(k)) * floor_ns

    The bound does not depend on k: a burst of k lines costs at least k floors,
    so every k delivers at most 1/floor lines per second."""
    ks = [int(x) for x in ks]
    budget = family_lines - max(ks)
    if budget <= 0:
        return 0.0
    return budget * floor_ns * 1e-9


def probe_argv(kernel, arm, run, out, threads, a, points=None):
    """The exact argv for one census run. One CHA group, one M2M set, at most
    one UPI set, one arm, one kernel.

    @points names the rungs for the manifest and defaults to this curve's
    names; phase 0 runs two of them and passes its own two names, so the list
    always has one name per rung."""
    grp, m2m, upi = run
    if points is None:
        points = POINT[(kernel, arm)]
    argv = [BIN, "--out-dir", out,
            "--host-node", "1", "--mem-node", str(MEMNODE[arm]),
            "--pressure-dir", PRESS_DIR[kernel],
            "--threads", threads,
            "--map-in", a.map_in,
            "--probe-cha", a.probe_cha,
            "--reps", str(a.reps),
            "--sample-window-s", a.sample_window_s,
            "--warmup-s", a.warmup_s,
            "--samples", a.samples,
            "--cha-group", grp,
            # Every set is passed EXPLICITLY, defaults included, so the argv in
            # runner.json is the whole configuration and no reader has to know
            # what the probe's default was on the day (ds part 2 Task 5 step 2).
            "--m2m-set", m2m,
            "--upi-set", upi,
            "--vcore-set", VCORE[kernel],
            "--press-set", VCORE[kernel],
            "--point-names", ",".join(points)]
    # G-press's top-rung half (ds twin section 5.2): armed only where the
    # thread ladder's phase 0 measured what this kernel and arm can deliver.
    c = CEILING.get((kernel, arm))
    if c:
        argv += ["--ceiling-gib-s", "%g" % c]
    if a.chunk_bytes:
        argv += ["--chunk-bytes", a.chunk_bytes]
    if a.ws_per_core:
        argv += ["--ws-per-core", a.ws_per_core]
    # Rev 2 of the thread ladder (2026-09-04) added --stripe-split; the census
    # only passes it through.  Default empty = the probe's default (fixed):
    # the 2026-09-04 census was taken on rev-1 stripes and re-running it on
    # the pool split is a separate call (ladder ds section 11 item 14).
    if getattr(a, "stripe_split", ""):
        argv += ["--stripe-split", a.stripe_split]
    return argv


def burst_argv(arm, out, threads, window_s, a, points=None):
    """The exact argv for one burst run (ds part 1 section 3 item 4, 4.2).

    Fixed by the ds and not swept: CHA group `occ`, M2M set `dir`, both core
    sets `store`.  There is no press_only pass and no X difference here -- the
    counters ride along as a record, and the measurement is the rdtscp."""
    if points is None:
        points = POINT[("nt", arm)]
    argv = [BIN, "--out-dir", out,
            "--host-node", "1", "--mem-node", str(MEMNODE[arm]),
            "--pressure-dir", PRESS_DIR["nt"],
            "--threads", threads,
            "--map-in", a.map_in,
            "--probe-cha", a.probe_cha,
            "--reps", str(a.reps),
            "--sample-window-s", "%.6g" % window_s,
            "--warmup-s", a.warmup_s,
            "--samples", a.samples,
            "--cha-group", "occ",
            "--m2m-set", "dir",
            "--upi-set", "none",
            "--vcore-set", "store",
            "--press-set", "store",
            "--probe-op-burst",
            "--burst-k", a.burst_k,
            "--point-names", ",".join(points)]
    c = CEILING.get(("nt", arm))
    if c:
        argv += ["--ceiling-gib-s", "%g" % c]
    if a.chunk_bytes:
        argv += ["--chunk-bytes", a.chunk_bytes]
    if a.ws_per_core:
        argv += ["--ws-per-core", a.ws_per_core]
    # Rev 2 of the thread ladder (2026-09-04) added --stripe-split; the census
    # only passes it through.  Default empty = the probe's default (fixed):
    # the 2026-09-04 census was taken on rev-1 stripes and re-running it on
    # the pool split is a separate call (ladder ds section 11 item 14).
    if getattr(a, "stripe_split", ""):
        argv += ["--stripe-split", a.stripe_split]
    return argv


def campaign(a, m3_cms_home=True):
    """Every cell, in run order: kernel outer, arm next, run number inside, and
    the two burst runs last (ds part 1 section 4.3).

    A cell is a dict, not a tuple: it carries seven fields and a tuple of seven
    is unreadable at every call site."""
    kernels = [k for k in a.kernels.split(",") if k]
    arms = [x for x in a.arms.split(",") if x]
    cells = []
    for k in kernels:
        for arm in arms:
            for grp, m2m, upi in census_runs(k, arm, m3_cms_home):
                cells.append({
                    "kind": "census", "kernel": k, "arm": arm,
                    "cha_group": grp, "m2m_set": m2m, "upi_set": upi,
                    "threads": THREADS[(k, arm)],
                    "points": POINT[(k, arm)],
                    "out": run_dir(k, arm, a.stamp, grp, a.phase0),
                })
    if "nt" in kernels and not a.no_burst:
        win = a.burst_window_s_val
        for arm in arms:
            cells.append({
                "kind": "burst", "kernel": "nt", "arm": arm,
                "cha_group": "occ", "m2m_set": "dir", "upi_set": "none",
                "threads": THREADS[("nt", arm)],
                "points": POINT[("nt", arm)],
                "window_s": win,
                "out": burst_dir(arm, a.stamp, a.phase0),
            })
    return cells


def phase0_campaign(a, m3_cms_home=True):
    """ds part 1 section 4.4: P2 `nt` only, N in {0, 31}, 1 rep, all ten census
    runs (so every M2M set is exercised) plus one burst run.  About fifteen
    minutes, and it answers six questions before the hour and a half."""
    cells = []
    for grp, m2m, upi in census_runs("nt", "s1mem", m3_cms_home):
        cells.append({
            "kind": "census", "kernel": "nt", "arm": "s1mem",
            "cha_group": grp, "m2m_set": m2m, "upi_set": upi,
            "threads": a.threads, "points": ["parked", "top"],
            "out": run_dir("nt", "s1mem", a.stamp, grp, True),
        })
    if not a.no_burst:
        cells.append({
            "kind": "burst", "kernel": "nt", "arm": "s1mem",
            "cha_group": "occ", "m2m_set": "dir", "upi_set": "none",
            "threads": a.threads, "points": ["parked", "top"],
            "window_s": a.burst_window_s_val,
            "out": burst_dir("s1mem", a.stamp, True),
        })
    return cells


def cell_argv(c, a):
    """One dispatch point, so the census and the burst argv can never diverge
    in the shared half (map, reps, warmup, samples, probe CHA)."""
    if c["kind"] == "burst":
        return burst_argv(c["arm"], c["out"], c["threads"], c["window_s"], a,
                          c["points"])
    return probe_argv(c["kernel"], c["arm"],
                      (c["cha_group"], c["m2m_set"], c["upi_set"]),
                      c["out"], c["threads"], a, c["points"])


# ------------------------------------------------------------- phase 0 report
def load_reducer():
    """The reducer's PURE functions, by path (there is no package here).

    Returns None if the reducer has not been written yet, so --selftest and a
    dry run keep working while the two halves are built in parallel."""
    if not os.path.exists(REDUCER):
        return None
    try:
        spec = importlib.util.spec_from_file_location(
            "reduce_selfload_qchain", REDUCER)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
    except Exception as e:                       # a half-written reducer
        print(f"[phase0] cannot import {REDUCER}: {e}", file=sys.stderr)
        return None
    need = ("residency", "identity", "ident_ok", "sum_visible",
            "upi_clock_hz", "knee_fit")
    missing = [n for n in need if not hasattr(mod, n)]
    if missing:
        print(f"[phase0] {os.path.basename(REDUCER)} is missing "
              f"{', '.join(missing)} -- the six pure functions of ds part 2 "
              f"Task 6 are this script's only interface to it",
              file=sys.stderr)
        return None
    return mod


def _f(row, col):
    """A CSV field as a float, or None. Empty is not zero: an unprogrammed
    counter slot writes an empty column, and reading it as 0 turns 'not
    measured' into 'measured nothing'."""
    v = (row.get(col) or "").strip()
    if not v:
        return None
    try:
        return float(v)
    except ValueError:
        return None


def _res_ns(red, occ, ins, ghz=U_GHZ):
    """Mean residency in ns through the reducer's own arithmetic.

    reduce_selfload_qchain.residency(occ, ins, hz) is the frozen name; its
    third argument is spelled `hz`, so it is fed Hz, and it returns ns.  The
    magnitude guard below costs nothing and catches the one way that contract
    could change without the signature changing -- a return in seconds.  No
    queue on this chain sits for a millisecond."""
    if occ is None or ins is None or ins <= 0.0:
        return None
    v = red.residency(occ, ins, ghz * 1e9)
    if v is None:
        return None
    return v * 1e9 if abs(v) < 1e-3 else v


# Which slots of a --m2m-set carry the occupancy + inserts pair, and what the
# ds says each insert count should be per line (ds part 1 section 5.1 rows
# 9-12).  `None` = the ds calls this one a measurement, not an identity:
# whether an `nt` write shows up as posted or non-posted is result 6.5.
M2M_PAIRS = {
    "tracker":      {"occ": (0, 2), "ins": (1, 3), "ident": {"rd": 1.0, "nt": 1.0}},
    "wr_posted":    {"occ": (0, 2), "ins": (1, 3), "ident": {"rd": 0.0, "nt": None}},
    "wr_nonposted": {"occ": (0, 2), "ins": (1, 3), "ident": {"rd": 0.0, "nt": None}},
    "rxc_wpqcrd":   {"occ": (0,), "ins": (1,), "ident": {"rd": 1.0, "nt": 1.0}},
    # `dir` is the legacy four counters -- lookups and updates, not a queue.
    "dir":          {"occ": (), "ins": (), "ident": {}},
}
# The CHA-side pairs the ds judges at N = 0.  The rest of the groups are CMS
# tile censuses, judged only on CHA X's RxR difference (ds section 5.2
# G-ident), and the TxR half is recorded and not judged.
CHA_IDENT = {"ingress": 1.0, "tor_drd": 1.0, "tor_wcilf": 1.0,
             "cms_rx_ad": 1.0, "cms_rx_bl": None, "occ": None}


def _parked_rows(path):
    """The N = 0 rows of a result.csv. At N = 0 the press_only window is a pure
    ambient window, which is what makes the co_run minus press_only difference
    the probe's own insert count."""
    rows = []
    if not os.path.exists(path):
        return rows
    with open(path) as fh:
        for r in csv.DictReader(fh):
            n = (r.get("press_threads_active") or "").strip()
            if n == "0":
                rows.append(r)
    return rows


def _all_rows(path):
    if not os.path.exists(path):
        return []
    with open(path) as fh:
        return list(csv.DictReader(fh))


def _med(xs):
    xs = [x for x in xs if x is not None]
    return statistics.median(xs) if xs else None


def phase0_report(a, cells, red):
    """ds part 1 section 4.4: the six questions, printed. One `no` stops the
    campaign and sends the operator back to section 11 item 4.

    This prints; it does not decide.  The reducer owns every number that ships
    and the operator owns the verdict."""
    print("\n" + "=" * 72)
    print("[phase0] ds part 1 section 4.4 -- the six questions")
    print("=" * 72)
    if red is None:
        print("  reduce_selfload_qchain.py is not importable; questions 1, 4 "
              "and 5 need its pure functions and are SKIPPED.  Everything "
              "below that does not need them still prints.")

    census = [c for c in cells if c["kind"] == "census"]
    bursts = [c for c in cells if c["kind"] == "burst"]

    # -- 1. identity of every new pair at N = 0 (gate G-ident) ---------------
    print("\n1. G-ident at N = 0: (ins_co - ins_po) / probe_lines vs the ds's "
          "identity, tolerance 0.15")
    if red is None:
        print("   SKIPPED (needs identity / ident_ok)")
    else:
        for c in census:
            rows = _parked_rows(os.path.join(c["out"], "result.csv"))
            if not rows:
                print(f"   {c['cha_group']:12s} no N = 0 row -- the run "
                      f"produced nothing")
                continue
            for r in rows:
                samples = _f(r, "probe_lines")
                # CHA side: CHA X's own difference, slot 1 = the inserts of
                # whatever pair this group programmed.
                ins_co, ins_po = _f(r, "x_s1_co"), _f(r, "x_s1_po")
                want = CHA_IDENT.get(c["cha_group"], None)
                v = (red.identity(ins_co, ins_po, samples)
                     if None not in (ins_co, ins_po, samples) else None)
                verdict = ("record" if want is None else
                           ("ok" if v is not None and red.ident_ok(v, want, 0.15)
                            else "FAIL"))
                print(f"   {c['cha_group']:12s} cha X ins/sample = "
                      f"{'--' if v is None else '%.3f' % v}  "
                      f"want {want}  {verdict}")
                # perf side: the M2M pair of this run's set.  There is no
                # press_only column for the M2M handle in schema 10, so the
                # ambient half of the difference is not available and the
                # ratio below is co_run only -- said out loud rather than
                # printed as if it were the gate's quantity.
                pi = M2M_PAIRS.get(c["m2m_set"], M2M_PAIRS["dir"])
                if pi["ins"]:
                    ins = sum(x for x in (_f(r, "m2m_s%d" % s)
                                          for s in pi["ins"]) if x is not None)
                    v = (red.identity(ins, 0.0, samples)
                         if samples else None)
                    want = pi["ident"].get(c["kernel"])
                    verdict = ("record" if want is None else
                               ("ok" if v is not None and
                                red.ident_ok(v, want, 0.15) else "FAIL"))
                    print(f"   {'':12s} m2m {c['m2m_set']:12s} "
                          f"ins/sample = "
                          f"{'--' if v is None else '%.3f' % v}  "
                          f"want {want}  {verdict}  "
                          f"(co_run only: schema 10 has no m2m press_only "
                          f"column)")
                if c["upi_set"] != "none":
                    ck = _f(r, "upi_r3")     # CLOCKTICKS rides in upi_ll
                    w = _f(r, "window_s")
                    if ck is not None and w:
                        print(f"   {'':12s} upi {c['upi_set']:12s} link clock "
                              f"= {red.upi_clock_hz(ck, w) / 1e9:.3f} GHz")

    # -- 2. one handle per PMU (gate G-mux) ---------------------------------
    print("\n2. G-mux: every perf handle's mux_frac must be 1.0 (ds section 9 "
          "item 12 -- one handle per PMU)")
    worst = {}
    for c in census:
        for r in _all_rows(os.path.join(c["out"], "result.csv")):
            for col in ("m2m_mux_frac", "upi_mux_frac"):
                v = _f(r, col)
                if v is None:
                    continue
                if col not in worst or v < worst[col][0]:
                    worst[col] = (v, c["cha_group"])
    if not worst:
        print("   no mux_frac column had a value -- the probe wrote none")
    for col, (v, g) in sorted(worst.items()):
        print(f"   {col:14s} worst {v:.3f} (run {g})  "
              f"{'ok' if v >= 0.999 else 'FAIL -- a second handle is open'}")

    # -- 3. the M3UPI / UPI handles are not opened on P2 ---------------------
    print("\n3. M3UPI / UPI: not opened on P2 (there is no remote hop), so "
          "phase 0 does not check them.")
    print("   The first P4 run does -- gate G-ident's P4 row.  --upi-set on "
          "the phase-0 runs: "
          f"{sorted(set(c['upi_set'] for c in census))}")

    # -- 4. sum_visible against the probe's p50 at N = 0 ---------------------
    print("\n4. sum_visible_ns at N = 0 vs the probe's p50: with nothing "
          "loaded, the new segments should be near zero and the difference "
          "should be the twin's `Core` (tens of ns).")
    if red is None:
        print("   SKIPPED (needs sum_visible)")
    else:
        row, p50s = {}, []
        for c in census:
            for r in _parked_rows(os.path.join(c["out"], "result.csv")):
                p50s.append(_f(r, "lat_p50_ns"))
                occ, ins = _f(r, "tor_occupancy"), _f(r, "tor_inserts")
                res = _res_ns(red, occ, ins)
                # The summary's names, so sum_visible sees the row it expects.
                key = {"ingress": "irq_res", CLASS[c["kernel"]]: "class_res",
                       "cms_rx_ad": "cms_rx_ad_res",
                       "cms_rx_bl": "cms_rx_bl_res",
                       "cms_tx_h_ad": "cms_tx_h_ad_res",
                       "cms_tx_v_ad": "cms_tx_v_ad_res",
                       "cms_tx_h_bl": "cms_tx_h_bl_res",
                       "cms_tx_v_bl": "cms_tx_v_bl_res"}.get(c["cha_group"])
                if key and res is not None:
                    row.setdefault(key, []).append(res)
                pi = M2M_PAIRS.get(c["m2m_set"], M2M_PAIRS["dir"])
                if pi["ins"]:
                    o = sum(x for x in (_f(r, "m2m_s%d" % s)
                                        for s in pi["occ"]) if x is not None)
                    i = sum(x for x in (_f(r, "m2m_s%d" % s)
                                        for s in pi["ins"]) if x is not None)
                    mres = _res_ns(red, o, i)
                    mkey = {"tracker": "m2m_tracker_res",
                            "wr_posted": "m2m_wr_posted_res",
                            "wr_nonposted": "m2m_wr_nonposted_res",
                            "rxc_wpqcrd": "m2m_rxc_ad_res"}[c["m2m_set"]]
                    if mres is not None:
                        row.setdefault(mkey, []).append(mres)
        srow = {k: _med(v) for k, v in row.items()}
        srow.setdefault("core_ns", None)
        p50 = _med(p50s)
        try:
            sv = red.sum_visible(srow, "nt", "s1mem")
        except Exception as e:
            sv = None
            print(f"   sum_visible raised {e!r} on a phase-0 row -- the row "
                  f"this script assembles carries only the segments phase 0 "
                  f"ran")
        if sv is None or p50 is None:
            print(f"   not computable: p50 = {p50}, sum_visible = {sv}")
        else:
            print(f"   p50 = {p50:.1f} ns, sum_visible = {sv:.1f} ns, "
                  f"gap = {p50 - sv:.1f} ns")
        for k in sorted(srow):
            if srow[k] is not None:
                print(f"      {k:22s} {srow[k]:8.1f} ns")

    # -- 5. the burst curve --------------------------------------------------
    print("\n5. burst probe at N = 0: is there a knee, and is ALL_REQUESTS "
          "per burst equal to k? (gate G-burst)")
    if red is None:
        print("   SKIPPED (needs knee_fit)")
    for c in bursts:
        rows = [r for r in _all_rows(os.path.join(c["out"], "result.csv"))
                if (r.get("press_threads_active") or "").strip() == "0"]
        if not rows:
            print(f"   {os.path.basename(c['out'])}: no N = 0 row")
            continue
        byk = {}
        for r in rows:
            k = _f(r, "burst_k")
            if k is None or k < 0:
                continue
            byk.setdefault(int(k), []).append(r)
        for k in sorted(byk):
            p50 = _med([_f(r, "lat_p50_ns") for r in byk[k]])
            nb = _med([_f(r, "burst_count") for r in byk[k]])
            allreq = _med([_f(r, "vcore_offc_occ") for r in byk[k]])
            per = (allreq / nb) if (allreq and nb) else None
            ok = "ok" if per is not None and abs(per - k) <= 0.1 * k else "FAIL"
            print(f"   k = {k:3d}  burst p50 = "
                  f"{'--' if p50 is None else '%8.1f' % p50} ns  "
                  f"ALL_REQUESTS/burst = "
                  f"{'--' if per is None else '%6.2f' % per}  {ok}")
        if red is not None:
            ks = sorted(byk)
            p50s = [_med([_f(r, "lat_p50_ns") for r in byk[k]]) for k in ks]
            if all(v is not None for v in p50s) and len(ks) >= 4:
                print(f"   knee_fit -> {red.knee_fit(ks, p50s)!r}")

    # -- 6. the top rung against the thread ladder ---------------------------
    print("\n6. N = 31 achieved_total vs the thread ladder's phase 0 (ds "
          "section 9 item 17: opening perf on 31 pressure cores must not cost "
          "more than 3 %)")
    ref = CEILING.get(("nt", "s1mem"))
    tops = []
    for c in census:
        for r in _all_rows(os.path.join(c["out"], "result.csv")):
            if (r.get("press_threads_active") or "").strip() == "31":
                v = _f(r, "achieved_total_gib_s")
                if v is not None:
                    tops.append(v)
    got = _med(tops)
    if ref is None or got is None:
        print(f"   not computable: ladder = {ref}, this campaign = {got}")
    else:
        d = 100.0 * (got - ref) / ref
        print(f"   ladder {ref:.2f} GiB/s, this campaign {got:.2f} GiB/s, "
              f"{d:+.1f} %  {'ok' if abs(d) <= 3.0 else 'FAIL'}")
    print("\n[phase0] one `FAIL` stops the campaign -- ds part 1 section 11 "
          "item 4.")
    print("=" * 72)


# ------------------------------------------------------------------ main
def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[5])
    p.add_argument("--kernels", default=",".join(KERNELS))
    p.add_argument("--arms", default=",".join(ARMS))
    p.add_argument("--threads", default="",
                   help="override the per-(kernel, arm) rung list of ds "
                        "section 4.1; empty = use it")
    p.add_argument("--reps", type=int, default=3,
                   help="the probe sweeps them serpentine -- rep 1 up, rep 2 "
                        "down, rep 3 up -- so this must be passed WHOLE and "
                        "never split into three runs")
    p.add_argument("--stamp", default=time.strftime("%Y%m%d_%H%M%S"))
    p.add_argument("--sample-window-s", default="2")
    p.add_argument("--warmup-s", default="2")
    p.add_argument("--samples", default="16000",
                   help="a FLOOR for the solo pass, not a cap: the probe is "
                        "unthrottled in threads mode")
    p.add_argument("--burst-k", default=BURST_K)
    p.add_argument("--family-lines", type=int, default=FAMILY_LINES_DEFAULT,
                   help="the CHA family's line count, for the burst window "
                        "bound of ds section 9 item 19. Lower it after "
                        "reading the probe's `[family] cha N: m=` line")
    p.add_argument("--burst-window-s", default="auto",
                   help="the burst runs\' --sample-window-s. auto = the "
                        "census window. The ds section 9 item 19 budget is "
                        "NOT a window length here -- the probe caps the "
                        "co-run window at family_lines / k BURSTS and goes "
                        "quiet for the rest of it, so the window may be as "
                        "long as any other")
    p.add_argument("--no-burst", action="store_true",
                   help="census only -- the burst runs are a separate "
                        "deliverable and can be re-run alone")
    p.add_argument("--m3-cms-home", default="auto",
                   choices=["auto", "yes", "no"],
                   help="auto = read the M3UPI CMS inserts event once with "
                        "perf and use it only if it counts (ds part 2 Task 4 "
                        "step 2)")
    p.add_argument("--chunk-bytes", default="")
    p.add_argument("--ws-per-core", default="")
    p.add_argument("--stripe-split", default="", choices=["", "fixed", "pool"],
                   help="passed through to the probe; empty = its default")
    p.add_argument("--map-in", default=DEFAULT_MAP)
    p.add_argument("--probe-cha", default="auto")
    p.add_argument("--clear-s", type=float, default=60.0)
    p.add_argument("--wait-rig", action="store_true",
                   help="wait for the box instead of refusing")
    p.add_argument("--phase0", action="store_true")
    p.add_argument("--dry-run", action="store_true")
    p.add_argument("--no-reduce", action="store_true")
    p.add_argument("--selftest", action="store_true")
    a = p.parse_args(argv)

    if a.selftest:
        return selftest()

    # ds section 4.4: phase 0 is P2 `nt`, two rungs, one rep.  Set before the
    # cell list is built -- the ladder's copy of this got away with the
    # opposite order only because its phase-0 builder read neither field.
    if a.phase0:
        a.reps = 1
        a.threads = "0,31"
        a.kernels, a.arms = "nt", "s1mem"

    # The burst window, computed before anything runs (ds section 9 item 19).
    ks = [int(x) for x in a.burst_k.split(",") if x.strip()]
    bound = burst_window_s(a.family_lines, ks)
    if a.burst_window_s == "auto":
        # The census window.  The family budget is the PROBE's to enforce (it
        # counts bursts), so the burst runs need no shorter window -- and a
        # 2.10 ms one would be below the probe's own 0.1 s floor anyway.
        a.burst_window_s_val = float(a.sample_window_s)
    else:
        a.burst_window_s_val = float(a.burst_window_s)
    print(f"[burst] family {a.family_lines} lines, floor "
          f"{BURST_LINE_NS_FLOOR:.1f} ns/line -> the family is spent after "
          f"about {bound * 1e3:.3f} ms at k=1; past that the PROBE stops "
          f"issuing (hbl_burst_plan), so the window keeps its length and no "
          f"line is written twice (ds section 9 item 19)", flush=True)
    if not a.no_burst:
        # THE BUDGET, PER k.  The probe enforces it by counting bursts, so the
        # window keeps its ordinary length; what matters here is whether the
        # THINNEST k still leaves a readable distribution.
        thin = [(k, a.family_lines // k) for k in ks
                if a.family_lines // k < BURST_MIN_PER_WINDOW]
        print("[burst] per-window burst budget (family / k): "
              + "; ".join(f"{k}:{a.family_lines // k}" for k in ks),
              flush=True)
        if thin:
            print(f"WARNING: {', '.join(f'k={k} leaves {n} bursts' for k, n in thin)}"
                  f" -- below {BURST_MIN_PER_WINDOW}, which is a thin "
                  f"histogram to take a median from. The probe caps the window "
                  f"by bursts (ds section 9 item 19 is honoured either way); "
                  f"shorten the k list or accept the wider quantiles.",
                  file=sys.stderr)
        if a.burst_window_s_val <= PROBE_WINDOW_FLOOR_S:
            print(f"REFUSED: --burst-window-s {a.burst_window_s_val} is at or "
                  f"below the probe's own floor of {PROBE_WINDOW_FLOOR_S} s; "
                  f"host_bw_lat_probe would refuse every burst run and write "
                  f"no rows.", file=sys.stderr)
            return 1

    # ds part 2 Task 4 step 2.  Asked once, before the run list is built.
    m3ok, m3why = True, "assumed (--m3-cms-home yes)"
    if a.m3_cms_home == "no":
        m3ok, m3why = False, "disabled (--m3-cms-home no)"
    elif a.m3_cms_home == "auto" and not a.dry_run and os.geteuid() == 0:
        m3ok, m3why = m3_cms_home_available()
    elif a.m3_cms_home == "auto":
        # An uncore perf event needs root, and a non-root `perf stat` that
        # fails would read as "the box does not publish it" -- a false
        # negative that quietly drops a chain segment.  The run list keeps the
        # set; the root check below stops the campaign anyway.
        m3why = "not probed (dry run, or not root)"
    if not m3ok:
        print(f"[m3upi] the CMS events do not count on this box's M3UPI "
              f"({m3why}); `m3_cms_home` is replaced by `none` and the "
              f"substitution goes in runner.json")

    cells = phase0_campaign(a, m3ok) if a.phase0 else campaign(a, m3ok)
    if a.threads and not a.phase0:
        # An overridden rung list is not the ds's four or five points any
        # more, so it cannot keep their names: `plateau` on a rung that is not
        # N = 8 would be a lie in the manifest.  Name them after the rung.
        rungs = [x for x in a.threads.split(",") if x]
        for c in cells:
            c["threads"] = a.threads
            c["points"] = ["n%s" % x for x in rungs]

    ncensus = len([c for c in cells if c["kind"] == "census"])
    print(f"[plan] {'phase 0' if a.phase0 else 'phase 1'}: {len(cells)} runs "
          f"({ncensus} census + {len(cells) - ncensus} burst), reps {a.reps}")
    for c in cells:
        print(f"    {c['kind']:6s} {c['kernel']:2s} {PATHNAME[c['arm']]:26s} "
              f"{c['cha_group']:12s} m2m={c['m2m_set']:12s} "
              f"upi={c['upi_set']:12s} n={c['threads']:12s} -> "
              f"{os.path.relpath(c['out'], REPO)}")
    if a.dry_run:
        for c in cells:
            print(" ".join(cell_argv(c, a)))
        return 0

    if not os.path.exists(BIN):
        print(f"REFUSED: {BIN} is not built (make tests)", file=sys.stderr)
        return 1
    if not os.path.exists(a.map_in):
        print(f"REFUSED: --map-in {a.map_in} does not exist. The family is a "
              f"coset of that table and there is no default that could be "
              f"right.", file=sys.stderr)
        return 1
    if os.geteuid() != 0:
        print("REFUSED: needs root (MMIO via sysfs, /dev/cpu/*/msr, mlock). "
              "Re-run under sudo.", file=sys.stderr)
        return 1

    # ds section 9 danger 1.  The census is taken BEFORE the lock so a busy box
    # is a fast refusal rather than a block behind someone else's flock.
    busy = tenants()
    if busy and not a.wait_rig:
        print("REFUSED: the rig is busy -- " + "; ".join(busy) +
              "\nA queue census that starts behind another campaign's tail "
              "measures that campaign. Wait, or pass --wait-rig to have this "
              "script wait for you.", file=sys.stderr)
        return 1

    os.makedirs(LOGDIR, exist_ok=True)
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)
    # APPEND, never "w" (ds section 9 danger 1): the file carries a
    # hand-written history of who held the rig and why.
    lock = open(RIGLOCK, "a")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        print(f"[rig] another run holds {RIGLOCK} -- waiting")
        fcntl.flock(lock, fcntl.LOCK_EX)
    lock.write(f"{os.getpid()} selfload_qchain "
               f"{'phase0' if a.phase0 else 'phase1'} {a.stamp} "
               f"{datetime.now(timezone.utc).isoformat()}\n")
    lock.flush()
    print(f"[rig] lock acquired (pid {os.getpid()})")
    if a.wait_rig:
        wait_clear(a.clear_s)
    else:
        busy = tenants()
        if busy:
            print("REFUSED: a rig binary started between the census and the "
                  "lock -- " + "; ".join(busy), file=sys.stderr)
            return 1

    before = msr_1a4()
    print(f"[msr] 0x1a4 before the campaign: {before}")
    # A box that is ALREADY unprefetched was left that way by a killed run, and
    # every rung of this campaign would then be measured against a machine that
    # is not the one the thread ladder used -- silently, because the probe
    # would save 0x2f and "restore" it.  BITS 0-3 ONLY, not 0x2f: this box's
    # as-found value is 0x20 (bit 5, the L2 AMP prefetcher, off in its normal
    # state), so masking with 0x2f would refuse on a healthy machine.
    if any(int(v, 16) & 0x0f for v in before if v):
        print(f"REFUSED: MSR 0x1a4 is {before} -- the four CLASSIC HW "
              f"prefetchers are already off, so some earlier run died without "
              f"restoring them. "
              f"Put the machine back first:\n"
              f"    sudo wrmsr -a 0x1a4 0x20\n"
              f"(0x20 is this box's as-found value: bit 5, the L2 AMP "
              f"prefetcher, disabled and the four classic ones on.)",
              file=sys.stderr)
        return 1

    runner_dir = os.path.join(LOGDIR, f"qchain_{a.stamp}_runner")
    os.makedirs(runner_dir, exist_ok=True)
    man = {"stamp": a.stamp, "phase0": a.phase0, "reps": a.reps,
           "kernels": a.kernels, "arms": a.arms,
           "threads_table": {f"{k}/{arm}": v for (k, arm), v in THREADS.items()},
           "point_table": {f"{k}/{arm}": v for (k, arm), v in POINT.items()},
           "map_in": a.map_in, "probe_cha": a.probe_cha,
           "burst_k_list": a.burst_k,
           "family_lines": a.family_lines,
           "burst_window_bound_s": bound,
           "burst_window_s": a.burst_window_s_val,
           "burst_ran": not a.no_burst,
           "m3_cms_home_available": m3ok,
           "m3_cms_home_verdict": m3why,
           "msr_1a4_before": before, "cells": []}

    rc_worst = 0
    t_all = time.time()
    for i, c in enumerate(cells):
        print(f"\n[{i + 1}/{len(cells)}] {c['kind']} {c['kernel']} "
              f"{PATHNAME[c['arm']]} {c['cha_group']} m2m={c['m2m_set']} "
              f"upi={c['upi_set']} -> {c['out']}", flush=True)
        argv_i = cell_argv(c, a)
        t = time.time()
        # Popen + forwarding: a Ctrl-C aimed at this script (or at the sudo
        # wrapper) does NOT reach the child otherwise, and a probe killed
        # without its atexit running leaves 0x2f in MSR 0x1a4.
        proc = subprocess.Popen(argv_i)
        prev = {}

        def forward(signum, _frame):
            try:
                proc.send_signal(signum)
            except Exception:
                pass
        for sg in (signal.SIGINT, signal.SIGTERM):
            prev[sg] = signal.signal(sg, forward)
        try:
            rc = proc.wait()
        finally:
            for sg, h in prev.items():
                signal.signal(sg, h)
        el = time.time() - t
        nrows = csv_rows(c["out"])
        print(f"[{i + 1}/{len(cells)}] rc={rc} rows={nrows} in {el:.0f}s",
              flush=True)
        rec = dict(c)
        rec.update({"argv": argv_i, "rc": rc, "elapsed_s": el, "rows": nrows})
        man["cells"].append(rec)
        rc_worst = max(rc_worst, rc)
        if rc == 130:
            print("[run] INTERRUPTED -- stopping the campaign", file=sys.stderr)
            break
        # A REFUSED path inside the probe still exits 0 (exp_finish's contract,
        # shared with every other probe in the repo and not changed here), so
        # rc alone cannot tell a refusal from a run.  The ROW COUNT can: a
        # refusal writes none.  A census cell is one row per rung per rep; a
        # burst cell is one row per rung per rep PER k.
        nrung = len([x for x in c["threads"].split(",") if x])
        want = nrung * a.reps
        if c["kind"] == "burst":
            want *= len(ks)
        if nrows < want:
            print(f"REFUSED: {c['out']} produced {nrows} of {want} rows. The "
                  f"probe refused or aborted mid-sweep -- read its stderr "
                  f"above -- and the campaign is stopping rather than "
                  f"repeating it {len(cells) - i - 1} more times.",
                  file=sys.stderr)
            rc_worst = max(rc_worst, 2)
            break

    after = msr_1a4()
    man["msr_1a4_after"] = after
    man["elapsed_s"] = time.time() - t_all
    man["rc_worst"] = rc_worst
    with open(os.path.join(runner_dir, "runner.json"), "w") as f:
        json.dump(man, f, indent=2)
    if after != before:
        print(f"WARNING: MSR 0x1a4 is {after}, was {before}. The probe's "
              f"restore did not run. Fix by hand:\n"
              f"    sudo wrmsr -a 0x1a4 {before[0] if before else '0x20'}",
              file=sys.stderr)
    print(f"\n[done] {len(man['cells'])} runs, {man['elapsed_s'] / 60:.0f} min, "
          f"rc_worst={rc_worst}")
    print(f"[done] manifest {runner_dir}/runner.json")

    # Hand the tree back to the user BEFORE reducing: matplotlib lives in the
    # user's --user site-packages and a root reduce cannot import it.
    uid = os.environ.get("SUDO_UID")
    gid = os.environ.get("SUDO_GID")
    if uid and gid:
        for d in [c["out"] for c in cells] + [runner_dir]:
            for root, dirs, files in os.walk(d):
                for n in dirs + files:
                    try:
                        os.chown(os.path.join(root, n), int(uid), int(gid))
                    except OSError:
                        pass
            try:
                os.chown(d, int(uid), int(gid))
            except OSError:
                pass

    if a.phase0:
        phase0_report(a, cells, load_reducer())

    if not a.no_reduce and rc_worst != 130:
        user = os.environ.get("SUDO_USER")
        cmd = [sys.executable, REDUCER, "--stamp", a.stamp, "--root", REPO]
        if a.phase0:
            cmd.append("--phase0")
        if user:
            cmd = ["sudo", "-u", user, "-H"] + cmd
        print("\n[reduce] " + " ".join(cmd), flush=True)
        subprocess.call(cmd)
    return rc_worst


# ------------------------------------------------------------------ selftest
def selftest():
    """No hardware, no root: the run list, the rung tables and the argv shape.

    ds part 2 Task 5 step 4 fixes what it must check; every one of those is a
    thing that has silently gone wrong in an earlier campaign."""
    bad = 0

    def check(c, msg):
        nonlocal bad
        if not c:
            bad += 1
            print("FAIL: %s" % msg)

    class A:
        reps = 3
        sample_window_s = "2"
        warmup_s = "2"
        samples = "16000"
        chunk_bytes = ""
        ws_per_core = ""
        map_in = "/tmp/map.txt"
        probe_cha = "auto"
        stamp = "20260904_000000"
        arms = "s1mem,s0mem"
        kernels = "rd,nt"
        threads = ""
        burst_k = BURST_K
        family_lines = FAMILY_LINES_DEFAULT
        burst_window_s_val = 0.2
        no_burst = False
        phase0 = False

    # -- the rung tables (ds section 4.1) -----------------------------------
    for k in KERNELS:
        for arm in ARMS:
            rungs = [int(x) for x in THREADS[(k, arm)].split(",")]
            pts = POINT[(k, arm)]
            check(len(rungs) == len(pts),
                  "%s/%s: %d rungs but %d point names"
                  % (k, arm, len(rungs), len(pts)))
            check(rungs[0] == 0 and pts[0] == "parked",
                  "%s/%s must start at the unloaded control" % (k, arm))
            check(rungs == sorted(rungs) and len(set(rungs)) == len(rungs),
                  "%s/%s rungs must ascend without repeats" % (k, arm))
            check(rungs[-1] == 31, "%s/%s must end at the full socket"
                  % (k, arm))
    check(len(THREADS[("nt", "s1mem")].split(",")) == 5,
          "P2 nt carries the extra N = 8 rung (ds section 11 item 1)")
    check("plateau" in POINT[("nt", "s1mem")],
          "the P2 nt extra rung is named `plateau`")

    # -- the run list (ds section 4.2) --------------------------------------
    n2 = sum(len(census_runs(k, "s1mem")) for k in KERNELS)
    n4 = sum(len(census_runs(k, "s0mem")) for k in KERNELS)
    check(n2 == 20, "P2 is 2 kernels x 10 runs, got %d" % n2)
    check(n4 == 24, "P4 is 2 kernels x 12 runs, got %d" % n4)
    check(n2 + n4 == 44, "ds section 4.3 counts 44 census runs, got %d"
          % (n2 + n4))
    cells = campaign(A)
    check(len(cells) == 46, "44 census + 2 burst = 46 runs, got %d"
          % len(cells))
    check(len([c for c in cells if c["kind"] == "burst"]) == 2,
          "one burst run per arm")
    check([c["kind"] for c in cells][-2:] == ["burst", "burst"],
          "the burst runs go LAST (ds section 4.3)")
    # kernel outer, arm next, run number inside.
    order = [(c["kernel"], c["arm"]) for c in cells if c["kind"] == "census"]
    check(order == sorted(order, key=lambda x: (KERNELS.index(x[0]),
                                                ARMS.index(x[1]))),
          "run order must be kernel outer, arm next")

    # Every run's rungs are this (kernel, arm)'s, not a global ladder.
    for c in cells:
        check(c["threads"] == THREADS[(c["kernel"], c["arm"])],
              "%s/%s got rungs %s" % (c["kernel"], c["arm"], c["threads"]))
        check(c["points"] == POINT[(c["kernel"], c["arm"])],
              "%s/%s got point names %s" % (c["kernel"], c["arm"], c["points"]))

    # -- the M2M pairing: every set at least twice per arm (ds section 4.2:
    # "每个 M2M set 在每条 arm 上至少出现两次，两次互为复现"), so every M2M
    # residency has a repeat.  P4's two extra runs give `dir` and `tracker` a
    # third, which is a spare and not a problem.
    for k in KERNELS:
        for arm in ARMS:
            m2m = [x[1] for x in census_runs(k, arm)]
            for s in ("dir", "tracker", "wr_posted", "wr_nonposted",
                      "rxc_wpqcrd"):
                check(m2m.count(s) >= 2,
                      "%s/%s runs --m2m-set %s %d times, the ds says at least "
                      "twice" % (k, arm, s, m2m.count(s)))
            check(len(m2m) == (10 if arm == "s1mem" else 12),
                  "%s/%s has %d runs" % (k, arm, len(m2m)))

    # -- the UPI sets (ds section 4.2, section 9 item 14) -------------------
    for k in KERNELS:
        upi = [x[2] for x in census_runs(k, "s0mem")]
        check(set(upi) == set(UPI_SETS),
              "%s P4 does not cover UPI_SETS: %s" % (k, sorted(set(upi))))
        for s in UPI_SETS:
            check(upi.count(s) == 2,
                  "%s P4 runs --upi-set %s %d times, the ds says twice"
                  % (k, s, upi.count(s)))
        check(all(x == "none" for x in
                  (y[2] for y in census_runs(k, "s1mem"))),
              "%s P2 must open no UPI handle -- it never leaves the socket" % k)
        # One --upi-set per run is what keeps a CMS and a non-CMS M3UPI set out
        # of the same instance (manual p292).
        for grp, m2m, u in census_runs(k, "s0mem"):
            if u == "m3_cms_home":
                av = probe_argv(k, "s0mem", (grp, m2m, u), "/tmp/o",
                                THREADS[(k, "s0mem")], A)
                check(av.count("--upi-set") == 1,
                      "m3_cms_home must be the only M3UPI set in its run")
                check(av[av.index("--upi-set") + 1] == "m3_cms_home",
                      "m3_cms_home run carries the wrong --upi-set")
    # The `unavailable` substitution replaces m3_cms_home and nothing else.
    sub = [x[2] for x in census_runs("nt", "s0mem", m3_cms_home=False)]
    check(sub.count("none") == 2 and "m3_cms_home" not in sub,
          "an unavailable m3_cms_home must become `none`, twice: %s" % sub)
    check([a for a in sub if a != "none"] ==
          [a for a in (x[2] for x in census_runs("nt", "s0mem"))
           if a != "m3_cms_home"],
          "the substitution must touch no other set")

    # -- the class window belongs to its kernel ------------------------------
    for k in KERNELS:
        grps = [x[0] for x in census_runs(k, "s1mem")]
        check("class" not in grps, "`class` is a placeholder and must resolve")
        check(CLASS[k] in grps, "%s is missing its class window" % k)
        for other in KERNELS:
            if other != k:
                check(CLASS[other] not in grps,
                      "%s carries %s's class window" % (k, other))
    # The home-side TOR groups are P4 only.
    for k in KERNELS:
        p2 = [x[0] for x in census_runs(k, "s1mem")]
        p4 = [x[0] for x in census_runs(k, "s0mem")]
        check("torq_remote" in p4 and "torq_wbq" in p4,
              "%s P4 needs the home RRQ and WBQ" % k)
        check("torq_remote" not in p2 and "torq_wbq" not in p2,
              "%s P2 must not carry a home-side group" % k)

    # -- the argv ------------------------------------------------------------
    av = probe_argv("nt", "s0mem", ("cms_tx_h_bl", "wr_nonposted",
                                    "m3_flq_bl_wb"),
                    "/tmp/o", THREADS[("nt", "s0mem")], A)
    check("--targets" not in av, "the queue census must never pace")
    check(av[av.index("--mem-node") + 1] == "0", "s0mem is --mem-node 0")
    check(av[av.index("--pressure-dir") + 1] == "wr", "nt is --pressure-dir wr")
    check(av[av.index("--threads") + 1] == THREADS[("nt", "s0mem")],
          "the rung list is passed whole")
    check("--map-in" in av, "--map-in is mandatory")
    check("--victim-op" not in av,
          "the probe's op follows --pressure-dir; passing --victim-op would "
          "look like it could differ")
    check(av[av.index("--vcore-set") + 1] == "store" and
          av[av.index("--press-set") + 1] == "store",
          "nt uses the store set on BOTH the probe core and the pressure "
          "cores (ds section 4.2: --press-set = VCORE[kernel])")
    avr = probe_argv("rd", "s1mem", ("occ", "dir", "none"), "/tmp/o",
                     THREADS[("rd", "s1mem")], A)
    check(avr[avr.index("--vcore-set") + 1] == "offcore" and
          avr[avr.index("--press-set") + 1] == "offcore",
          "rd uses the offcore set on both")
    check(avr[avr.index("--mem-node") + 1] == "1", "s1mem is --mem-node 1")
    check(avr[avr.index("--point-names") + 1] ==
          ",".join(POINT[("rd", "s1mem")]),
          "--point-names carries this curve's point names verbatim")
    # One point NAME per rung, in every cell of both phases.  A mismatch here
    # is the manifest saying a run measured `plateau` when it measured N = 31.
    for c in cells:
        argv_c = cell_argv(c, A)
        names = argv_c[argv_c.index("--point-names") + 1].split(",")
        check(len(names) == len([x for x in c["threads"].split(",") if x]),
              "%s/%s %s: %d point names for %d rungs"
              % (c["kernel"], c["arm"], c["cha_group"], len(names),
                 len(c["threads"].split(","))))

    # ds section 4.2's last line: the two tid'd groups are NOT run -- the twin
    # measured that FILTER0.tid does not act on occupancy at all.
    for c in cells:
        argv_c = cell_argv(c, A)
        check("tor_own" not in argv_c and "irq_own" not in argv_c,
              "%s carries a tid'd group; the twin showed tid does not filter "
              "occupancy" % c["cha_group"])
    # The ceiling gate is armed only from a measured number, never a default.
    for kk, aa in list(CEILING):
        check(CEILING[(kk, aa)] > 0,
              "CEILING has a zero for %s/%s -- remove the entry instead"
              % (kk, aa))
    check("--ceiling-gib-s" not in
          probe_argv("rd", "s0mem", ("occ", "dir", "m3_rxc"), "/tmp/o",
                     THREADS[("rd", "s0mem")], A),
          "P4 has no measured top rung, so its gate must stay unarmed")

    # -- the burst run -------------------------------------------------------
    bav = burst_argv("s1mem", "/tmp/o", THREADS[("nt", "s1mem")], 0.2, A)
    for flag, val in (("--probe-op-burst", None), ("--burst-k", BURST_K),
                      ("--cha-group", "occ"), ("--m2m-set", "dir"),
                      ("--vcore-set", "store"), ("--press-set", "store"),
                      ("--upi-set", "none")):
        check(flag in bav, "the burst run needs %s" % flag)
        if val is not None and flag in bav:
            check(bav[bav.index(flag) + 1] == val,
                  "the burst run's %s must be %s" % (flag, val))
    check("--targets" not in bav, "the burst run must never pace")

    # ds section 4.1: the k list must straddle the knee, with enough points on
    # each side for the two-segment fit, and a knee at either end is not a
    # measurement (gate G-burst's third condition).
    ks = [int(x) for x in BURST_K.split(",")]
    check(ks == sorted(ks) and len(set(ks)) == len(ks),
          "the k list must ascend without repeats")
    check(ks[0] == 1, "the k list must start at one buffer")
    check(ks[-1] >= 64, "the k list must end far above any core's WC-buffer "
                        "count, or every knee reads as knee_open")
    check(len([x for x in ks if x <= 12]) >= 3,
          "fewer than 3 points below the expected knee: the left segment of "
          "the fit has no slope")
    check(len([x for x in ks if x >= 24]) >= 3,
          "fewer than 3 points above the expected knee: the right segment of "
          "the fit has no slope")

    # ds section 9 item 19: the window bound, and the arithmetic behind it.
    w = burst_window_s(FAMILY_LINES_DEFAULT, ks)
    lines = w * 1e9 / BURST_LINE_NS_FLOOR + max(ks)
    check(lines <= FAMILY_LINES_DEFAULT + 1e-6,
          "the window bound lets a window deliver %.0f lines into a family of "
          "%d" % (lines, FAMILY_LINES_DEFAULT))
    check(burst_window_s(100, [1000]) == 0.0,
          "a family smaller than one burst has no legal window")
    check(w < PROBE_WINDOW_FLOOR_S,
          "the bound is now above the probe's window floor -- the REFUSED "
          "message in main() is stale and must be revisited")

    # -- directories ---------------------------------------------------------
    check(len(set(c["out"] for c in cells)) == len(cells),
          "two runs share an output directory")
    d0 = run_dir("nt", "s1mem", "S", "occ", True)
    d1 = run_dir("nt", "s1mem", "S", "occ", False)
    check(d0.endswith("qchain_nt_s1mem_S_p0_occ"), "phase-0 dir: %s" % d0)
    check(d1.endswith("qchain_nt_s1mem_S_occ"), "phase-1 dir: %s" % d1)
    check(burst_dir("s0mem", "S", True).endswith("qchain_burst_nt_s0mem_S_p0"),
          "phase-0 burst dir")
    check(burst_dir("s0mem", "S", False).endswith("qchain_burst_nt_s0mem_S"),
          "phase-1 burst dir")

    # -- phase 0 (ds section 4.4) -------------------------------------------
    class P(A):
        phase0 = True
        threads = "0,31"
        reps = 1
        kernels = "nt"
        arms = "s1mem"
    p0 = phase0_campaign(P)
    check(len(p0) == 11, "phase 0 is 10 census runs + 1 burst, got %d"
          % len(p0))
    check(all(c["arm"] == "s1mem" and c["kernel"] == "nt" for c in p0),
          "phase 0 is P2 `nt` only")
    check(sorted(set(c["m2m_set"] for c in p0)) ==
          ["dir", "rxc_wpqcrd", "tracker", "wr_nonposted", "wr_posted"],
          "phase 0 must exercise all five M2M sets")
    check(all("_p0_" in c["out"] or c["out"].endswith("_p0") for c in p0),
          "every phase-0 directory must carry the p0 marker")
    for c in p0:
        argv_c = cell_argv(c, P)
        names = argv_c[argv_c.index("--point-names") + 1].split(",")
        check(names == ["parked", "top"],
              "phase 0 runs two rungs and must name them both: %s" % names)
        check(argv_c[argv_c.index("--threads") + 1] == "0,31",
              "phase 0 is N in {0, 31}")

    # -- the rig ------------------------------------------------------------
    # Every rig-binary alternative must survive ps(1)'s 15-byte truncation, or
    # the census silently never matches it.
    pats = RIG_BINS.pattern.replace("^(", "").replace(")$", "").split("|")
    check(all(len(x) <= 15 for x in pats),
          "a RIG_BINS alternative is longer than ps comm's 15 bytes")
    check("host_bw_lat_pro" in pats,
          "this campaign's own probe must be in the tenant census")
    bindir = os.path.join(REPO, "bin")
    if os.path.isdir(bindir):
        names = sorted(os.listdir(bindir))
        for p_ in pats:
            hits = [n for n in names if n.startswith(p_)]
            if not hits:
                continue                    # not built here; nothing to pin
            exact = [n for n in hits if n[:15] == p_]
            check(exact, "RIG_BINS has %r but no binary truncates to it "
                         "(candidates %s) -- the anchored regex can never "
                         "match" % (p_, hits))

    print("selftest: ok" if not bad else "selftest: FAILED (%d)" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
