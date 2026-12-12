#!/usr/bin/env python3
"""
File: python/experiments/rsf_bwlat/run_rsf_bwlat.py
Author: Peichen Guo

THE RSF bw-lat CAMPAIGN, driven end to end.
Design spec (methodology authority):
    doc/specs/2026-09-05-rsf-bwlat-ds.zh.md
Execution sheet:
    doc/specs/2026-09-05-rsf-bwlat-plan.zh.md
Results:
    doc/opened_issues/rsf_bwlat/README.md

WHAT IT RUNS.  bin/host_bw_lat_probe --threads with the rsf_bwlat options:
two PRESSURES (LS cores reading HDM = RSF lookups; RS cores writing HDM with
the wb kernel = RSF inserts + back-invalidations), two PROBES (an LS read of
HDM; an RS write of HDM timed RFO + writeback), two ARMS (the pressure's lines
all on the probe's home CHA X, or all on another CHA Y at the same
concentration).  Eight lines, two figures.  Phase 0 answers the seven
construction questions of ds section 4.3 first; phase 1 is the eight lines
over the full ladder; phase 2 repeats the construction on S1 DRAM at three
rungs (the twin that separates "the home CHA is busy" from "the RSF is busy").

DANGEROUS ACTIONS THIS SCRIPT OWNS (ds section 9):
  1. One rig.  Tenant census + the shared flock, opened in APPEND mode.
  2. The prefetchers: recorded before and after, SHOUT if they differ.
  3. 1 GiB hugepages on the HDM node (and on node 1 for the DRAM twin): the
     probe needs --pool-windows + 1 of them and the HDM node has none
     reserved.  Reserved here, RESTORED to the as-found value at exit and on
     SIGINT/SIGTERM, recorded in runner.json.  Never reduced below as-found.
  4. The CHA table is per boot; refuse if --map-in does not exist.
  5. The 31-core write stream to HDM is a new construction: the BMC SEL tail
     is printed after phase 0 so a new entry is seen before phase 1.

Usage:
    sudo python3 python/experiments/rsf_bwlat/run_rsf_bwlat.py --phase0
    sudo python3 python/experiments/rsf_bwlat/run_rsf_bwlat.py --stamp <stamp>
    sudo python3 python/experiments/rsf_bwlat/run_rsf_bwlat.py --phase2 --stamp <stamp>
    python3  python/experiments/rsf_bwlat/run_rsf_bwlat.py --selftest
    python3  python/experiments/rsf_bwlat/run_rsf_bwlat.py --dry-run --phase0
"""

import argparse
import atexit
import collections
import fcntl
import json
import os
import re
import signal
import subprocess
import sys
import time
from datetime import datetime, timezone

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
BIN = os.path.join(REPO, "bin", "host_bw_lat_probe")
LOGDIR = os.path.join(REPO, "log", "rsf_bwlat")
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")
REDUCER = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                       "reduce_rsf_bwlat.py")
DEFAULT_MAP = os.path.join(
    REPO, "log", "addr_map", "nail_mnode3_final_20260822_034525",
    "addr_map.txt")

# ds section 4.1: dense at the bottom, because host->HDM tops out at a few
# threads; 31 is every pressure core the socket has beside the probe's.
LADDER = "0,1,2,3,4,5,6,8,10,12,16,24,31"
# ds section 4.2 / 4.4: the short ladder for the thin groups and the twin.  Two
# mid rungs, not one: phase 0 (2026-09-05) put the read pressure's one-CHA
# ceiling at four threads and the CLFLUSH-bound write pressure's half-ceiling
# near eight, so one mid rung cannot serve both figures.
SHORT_LADDER = "0,2,8,31"
PHASE0_LADDER = "0,1,4,31"

PRESSURES = ["rd_ls", "wr_rs", "st_rs"]   # st_rs: ds rev 4 (2026-09-05), RS stores that stay resident
PROBES = ["rd_ls", "wr_rs"]
ARMS = ["same", "diff"]
FULL_GROUPS = ["occ", "torq_remote", "torq_wbq", "rs_ipq"]
SHORT_GROUPS = ["ingress", "tor_drd"]
# tor_drd is the READ pressure's HDM reach witness (IA_MISS_DRD inserts per
# line; the core's L3_MISS event books only a third of CXL-memory loads,
# phase 0 2026-09-05), so under rd_ls pressure it runs the whole ladder.
FULL_UNDER_RD = ["tor_drd"]
TWIN_GROUPS = ["occ", "torq_remote", "tor_drd"]

# LS = the device's socket = socket / node 1; RS = socket / node 0.  The probe
# re-derives the HOME socket from the device's PCIe numa_node; these two only
# say where the CORES of each kind sit.
KIND_NODE = {"rd_ls": 1, "wr_rs": 0, "st_rs": 0}
PRESS_DIR = {"rd_ls": "rd", "wr_rs": "wb", "st_rs": "st"}
DRAM_NODE = 1
BDF = "0000:bd:00.1"
POOL_WINDOWS = 8

# THE PROBE'S HOME CHA X.  "auto" lets the probe take the window's first
# line's home CHA, which differs run to run; a phase-0 run reports the value
# it chose and the operator pins it here so every line of the campaign shares
# one X (ds section 3.3, section 10 item 13).
PROBE_CHA = "6"          # phase 0 (2026-09-05, stamp 20260905_rsf2): window base_cha 6 on socket 1

# THE PHASE-0 TOP-RUNG BANDWIDTH, GiB/s, per (pressure, arm, mem_kind).  Empty
# until phase 0 has measured it; the operator pastes the numbers phase 0
# prints.  While empty, the top-rung half of G-press is unarmed and every
# top-rung cell says so (`g_press_top=off`).
CEILING = {
    # phase 0, stamp 20260905_rsf2, N = 31 achieved_total (GiB/s), the rd pressure
    ("rd_ls", "same", "hdm"): 2.87,
    ("rd_ls", "diff", "hdm"): 3.04,
    # phase 0 rerun, stamp 20260905_rsf3 (the RFO+WB probe), the wr pressure
    ("wr_rs", "same", "hdm"): 1.43,
    ("wr_rs", "diff", "hdm"): 1.48,
}

RIG_BINS = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test"
    r"|walker_probe|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat"
    r"|sf_evict_ack_pr|sf_knee_lifetim|hitme_s1_batch_|hitme_bwlat_pro"
    r"|cha_imc_bottlen|imc_pa_map_prob|dram_bwlat_prob|dram_rw_bwlat_p"
    r"|rsf_ws_bwlat_pr|osb_upi_bwlat_p)$"
)

Cell = collections.namedtuple(
    "Cell", "pressure probe arm mem_kind group threads out")


# ------------------------------------------------------------------ topology
def _read(path):
    with open(path) as fh:
        return fh.read().strip()


def _cpulist(s):
    out = []
    for tok in s.replace(" ", "").split(","):
        if not tok:
            continue
        if "-" in tok:
            a, b = tok.split("-")
            out += list(range(int(a), int(b) + 1))
        else:
            out.append(int(tok))
    return out


def hdm_node():
    """The CPU-less NUMA node with memory: hdm_discover()'s second rule."""
    base = "/sys/devices/system/node"
    for n in sorted(os.listdir(base)) if os.path.isdir(base) else []:
        if not n.startswith("node"):
            continue
        try:
            cl = _read(os.path.join(base, n, "cpulist"))
            mi = _read(os.path.join(base, n, "meminfo"))
        except OSError:
            continue
        m = re.search(r"MemTotal:\s+(\d+)", mi)
        if cl == "" and m and int(m.group(1)) > 0:
            return int(n[4:])
    return 2


def cpu0s(node):
    """cpu0 (the lower SMT thread) of every physical core on @node, ascending.
    The probe takes the FIRST as its victim; the park pool takes the rest."""
    cl = _cpulist(_read(f"/sys/devices/system/node/node{node}/cpulist"))
    heads = set()
    for c in cl:
        sib = _cpulist(_read(
            f"/sys/devices/system/cpu/cpu{c}/topology/thread_siblings_list"))
        heads.add(min(sib))
    return sorted(heads)


def park_cpus(node):
    """The probe socket's other 31 cores: `a,b,c,...` for --interf-cpus."""
    return ",".join(str(c) for c in cpu0s(node)[1:])


# ------------------------------------------------------------------ run list
def run_dir(pressure, probe, arm, mem_kind, stamp, group, phase):
    """ds section 7.1.  The p0 marker is an infix so a phase-0 directory sorts
    beside its phase-1 siblings; the twin carries `dram` in its name."""
    tag = "p0_" if phase == "p0" else ""
    return os.path.join(LOGDIR,
                        f"{pressure}_{probe}_{arm}_{mem_kind}_{stamp}_{tag}{group}")


def probe_argv(pressure, probe, arm, mem_kind, group, out, threads, a):
    """The exact argv for one run: one line, one group, one ladder."""
    host_node, press_node = KIND_NODE[probe], KIND_NODE[pressure]
    mem_node = a.hdm_node if mem_kind == "hdm" else DRAM_NODE
    argv = [BIN, "--out-dir", out,
            "--host-node", str(host_node), "--host-socket", str(host_node),
            "--press-node", str(press_node),
            "--mem-kind", mem_kind, "--mem-node", str(mem_node), "--bdf", BDF,
            "--pressure-dir", PRESS_DIR[pressure], "--probe-kind", probe,
            "--pool-cha", arm, "--pool-windows", str(a.pool_windows),
            "--diff-cha", "auto", "--probe-cha", a.probe_cha,
            "--threads", threads, "--map-in", a.map_in,
            "--reps", str(a.reps),
            "--sample-window-s", a.sample_window_s, "--warmup-s", a.warmup_s,
            "--samples", a.samples, "--cha-group", group,
            "--stripe-split", "pool",
            # A family pool leaves the stripe buffer unused: keep it one chunk
            # per worker.  The spread control IS the stripe buffer: 128 MiB
            # per core (3.9 GiB), which is what fits on the 16 GiB HDM node
            # beside the campaign's nine 1 GiB pages; at N = 31 the LLC's
            # re-hit share of a 128 MiB stripe is ~1 % (host_selfload rev 1,
            # section 7) and the spread cell runs at N = 31 only.
            "--ws-per-core", "128M" if arm == "spread" else "256K",
            "--press-set", "levels" if pressure == "rd_ls" else "none"]
    if press_node != host_node:
        # The probe's socket would otherwise sit at single-core turbo while
        # the pressure socket runs all-core (ds section 3.1): park its other
        # 31 cores in the interferer's spin loop, released never.
        argv += ["--interf-group", "parked", "--interf-cpus", park_cpus(host_node),
                 "--interf-threads", "31", "--interf-bytes", "64M"]
    c = CEILING.get((pressure, arm, mem_kind))
    if c:
        argv += ["--ceiling-gib-s", "%g" % c]
    return argv


def phase0_cells(a):
    """ds section 4.3, items 1-6.  Item 1 (does the CHA table hold on HDM) and
    item 2 (the home socket) are judged inside the first runs; items 3-6 each
    have a run of their own."""
    P = PHASE0_LADDER
    spec = [
        ("rd_ls", "rd_ls", "same", "hdm", "occ", P),          # ceiling, X, purity
        ("rd_ls", "rd_ls", "same", "hdm", "tor_drd", P),      # G-reach-rd (TOR)
        ("rd_ls", "rd_ls", "diff", "hdm", "occ", P),          # ceiling diff
        ("wr_rs", "wr_rs", "same", "hdm", "occ", P),          # G-fence-wr, ceiling
        ("wr_rs", "wr_rs", "diff", "hdm", "occ", P),          # ceiling diff
        ("wr_rs", "wr_rs", "same", "hdm", "torq_remote", P),  # G-reach-wr + G-ipq
        ("rd_ls", "rd_ls", "same", "hdm", "rs_ipq", "31"),    # ipq ~ 0 under lookups
        ("rd_ls", "rd_ls", "spread", "hdm", "occ", "31"),     # one-CHA vs spread
        ("wr_rs", "wr_rs", "spread", "hdm", "occ", "31"),
        # ds rev 4: the resident-store pressure -- ceiling, G-fence-wr, the IPQ witness (expected ~1/line now)
        ("st_rs", "wr_rs", "same", "hdm", "occ", P),
        ("st_rs", "rd_ls", "same", "hdm", "occ", P),
        ("st_rs", "wr_rs", "same", "hdm", "rs_ipq", P),
        ("st_rs", "wr_rs", "spread", "hdm", "occ", "31"),
        ("rd_ls", "rd_ls", "same", "hdm", "tor_cxl_ia", "31"),   # CXL_MEM_ACC A/B
        # The DRAM half of the A/B is a SPREAD run: the ratio it measures does
        # not depend on the arm, and node 1 cannot spare nine 1 GiB pages.
        ("rd_ls", "rd_ls", "spread", "dram", "tor_cxl_ia", "31"),
    ]
    cells = [Cell(*s, run_dir(s[0], s[1], s[2], s[3], a.stamp, s[4], "p0"))
             for s in spec]
    if a.lines:
        cells = [c for c in cells if f"{c.pressure}_{c.probe}_{c.arm}" in a.lines]
    return cells


def _short(a):
    return a.short_ladder


def phase1_cells(a):
    """ds section 4.4: pressure outer (one figure finishes before the next),
    then probe, arm, group; the two thin groups on the short ladder."""
    cells = []
    for pressure in PRESSURES:
        for probe in PROBES:
            for arm in ARMS:
                if a.lines and f"{pressure}_{probe}_{arm}" not in a.lines:
                    continue
                full = FULL_GROUPS + (FULL_UNDER_RD if pressure == "rd_ls" else [])
                for g in full:
                    if a.groups and g not in a.groups:
                        continue
                    cells.append(Cell(pressure, probe, arm, "hdm", g, a.threads,
                                      run_dir(pressure, probe, arm, "hdm",
                                              a.stamp, g, "p1")))
                for g in SHORT_GROUPS:
                    if g in full or (a.groups and g not in a.groups):
                        continue
                    cells.append(Cell(pressure, probe, arm, "hdm", g, _short(a),
                                      run_dir(pressure, probe, arm, "hdm",
                                              a.stamp, g, "p1")))
    return cells


def phase2_cells(a):
    """ds section 4.2: the S1 DRAM twin, eight lines, two groups, three rungs."""
    cells = []
    for pressure in PRESSURES:
        for probe in PROBES:
            for arm in ARMS:
                if a.lines and f"{pressure}_{probe}_{arm}" not in a.lines:
                    continue
                for g in TWIN_GROUPS:
                    cells.append(Cell(pressure, probe, arm, "dram", g, _short(a),
                                      run_dir(pressure, probe, arm, "dram",
                                              a.stamp, g, "p2")))
    return cells


# ------------------------------------------------------------------ rig
def tenants():
    out = subprocess.run(["ps", "-eo", "pid=,comm="], capture_output=True,
                         text=True).stdout
    hits = []
    for line in out.splitlines():
        parts = line.split(None, 1)
        if len(parts) == 2 and RIG_BINS.match(parts[1].strip()):
            hits.append(line.strip())
    return hits


def wait_clear(clear_s, poll_s=5.0):
    clear = 0.0
    while True:
        t = tenants()
        if t:
            if clear > 0:
                print(f"[rig] busy again after {clear:.0f}s clear: {t}")
            clear = 0.0
        else:
            clear += poll_s
            if clear >= clear_s:
                print(f"[rig] clear for {clear:.0f}s -- taking it")
                return
        time.sleep(poll_s)


def csv_rows(out):
    p = os.path.join(out, "result.csv")
    if not os.path.exists(p):
        return 0
    try:
        with open(p) as fh:
            return max(0, sum(1 for _ in fh) - 1)
    except OSError:
        return 0


def msr_1a4():
    try:
        out = subprocess.run(["rdmsr", "-a", "0x1a4"], capture_output=True,
                             text=True).stdout
        return sorted(set(x.strip() for x in out.split() if x.strip()))
    except FileNotFoundError:
        return []


# ------------------------------------------------------------------ hugepages
def hp1g_path(node, what="nr"):
    return (f"/sys/devices/system/node/node{node}/hugepages/"
            f"hugepages-1048576kB/{what}_hugepages")


_HP_ASFOUND = {}


def reserve_1g(node, want):
    """Make sure @node has >= @want FREE 1 GiB pages.  Records the as-found
    nr_hugepages once per node so restore_1g() can put it back.  Refuses when
    the kernel could not find the contiguous memory."""
    cur = int(_read(hp1g_path(node)))
    free = int(_read(hp1g_path(node, "free")))
    _HP_ASFOUND.setdefault(node, cur)
    if free >= want:
        return cur
    with open(hp1g_path(node), "w") as f:
        f.write(str(cur + (want - free)))
    got = int(_read(hp1g_path(node)))
    free2 = int(_read(hp1g_path(node, "free")))
    if free2 < want:
        raise SystemExit(f"REFUSED: node {node} has {free2} free 1 GiB pages "
                         f"after asking for {cur + (want - free)} (got {got}); "
                         f"need {want}.  Free memory on that node first.")
    print(f"[hugepages] node{node}: 1 GiB pages {cur} -> {got} ({free2} free)")
    return cur


def restore_1g():
    for node, asfound in _HP_ASFOUND.items():
        try:
            cur = int(_read(hp1g_path(node)))
            if cur != asfound:
                with open(hp1g_path(node), "w") as f:
                    f.write(str(asfound))
                print(f"[hugepages] node{node}: 1 GiB pages {cur} -> {asfound} "
                      f"(restored)", file=sys.stderr)
        except OSError as e:
            print(f"[hugepages] node{node}: restore failed: {e}", file=sys.stderr)


# ------------------------------------------------------------------ main
def main_parser():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[4])
    p.add_argument("--threads", default=LADDER)
    p.add_argument("--short-ladder", default=SHORT_LADDER,
                   help="the thin groups' and the DRAM twin's rungs")
    p.add_argument("--reps", type=int, default=3)
    p.add_argument("--stamp", default=time.strftime("%Y%m%d_%H%M%S"))
    p.add_argument("--sample-window-s", default="2")
    p.add_argument("--warmup-s", default="2")
    p.add_argument("--samples", default="16000")
    p.add_argument("--pool-windows", type=int, default=POOL_WINDOWS)
    p.add_argument("--probe-cha", default=PROBE_CHA)
    p.add_argument("--map-in", default=DEFAULT_MAP)
    p.add_argument("--hdm-node", type=int, default=-1,
                   help="-1 = discover (the CPU-less node with memory)")
    p.add_argument("--lines", default="",
                   help="comma list of <pressure>_<probe>_<arm> to run; "
                        "empty = all eight")
    p.add_argument("--groups", default="",
                   help="comma list of counter groups to run; empty = all")
    p.add_argument("--clear-s", type=float, default=60.0)
    p.add_argument("--phase0", action="store_true")
    p.add_argument("--phase2", action="store_true")
    p.add_argument("--dry-run", action="store_true")
    p.add_argument("--no-reduce", action="store_true")
    p.add_argument("--selftest", action="store_true")
    return p


def main(argv=None):
    a = main_parser().parse_args(argv)
    if a.selftest:
        return selftest()
    a.hdm_node = a.hdm_node if a.hdm_node >= 0 else hdm_node()
    a.lines = [x for x in a.lines.split(",") if x]
    a.groups = [x for x in a.groups.split(",") if x]

    if a.phase0:
        a.reps = 1
        cells = phase0_cells(a)
        phase = "phase 0"
    elif a.phase2:
        cells = phase2_cells(a)
        phase = "phase 2 (DRAM twin)"
    else:
        cells = phase1_cells(a)
        phase = "phase 1"

    print(f"[plan] {phase}: {len(cells)} runs, reps {a.reps}, HDM node "
          f"{a.hdm_node}, pool windows {a.pool_windows}, probe CHA {a.probe_cha}")
    for c in cells:
        print(f"    {c.pressure:5s} {c.probe:5s} {c.arm:6s} {c.mem_kind:4s} "
              f"{c.group:12s} N={c.threads:28s} -> {os.path.relpath(c.out, REPO)}")
    if a.dry_run:
        for c in cells:
            print(" ".join(probe_argv(c.pressure, c.probe, c.arm, c.mem_kind,
                                      c.group, c.out, c.threads, a)))
        return 0

    if not os.path.exists(BIN):
        print(f"REFUSED: {BIN} is not built (make tests)", file=sys.stderr)
        return 1
    if not os.path.exists(a.map_in):
        print(f"REFUSED: --map-in {a.map_in} does not exist", file=sys.stderr)
        return 1
    if os.geteuid() != 0:
        print("REFUSED: needs root (msr, hugepages, mlock)", file=sys.stderr)
        return 1

    os.makedirs(LOGDIR, exist_ok=True)
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)
    lock = open(RIGLOCK, "a")                     # APPEND: the file is history
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        print(f"[rig] another run holds {RIGLOCK} -- waiting")
        fcntl.flock(lock, fcntl.LOCK_EX)
    lock.write(f"{os.getpid()} rsf_bwlat {phase} {a.stamp} "
               f"{datetime.now(timezone.utc).isoformat()}\n")
    lock.flush()
    print(f"[rig] lock acquired (pid {os.getpid()})")
    wait_clear(a.clear_s)

    before = msr_1a4()
    print(f"[msr] 0x1a4 before the campaign: {before}")
    if any(int(v, 16) & 0x0f for v in before if v):
        print(f"REFUSED: MSR 0x1a4 is {before} -- the classic prefetchers are "
              f"already off; some earlier run died without restoring them.\n"
              f"    sudo wrmsr -a 0x1a4 0x20", file=sys.stderr)
        return 1

    # The 1 GiB pages, and their restore on every exit path.
    atexit.register(restore_1g)
    for sg in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sg, lambda s_, f_: sys.exit(130 if s_ == signal.SIGINT else 143))
    # Reserved PER CELL, by what that cell needs: a family pool needs the
    # probe window plus --pool-windows pages, a spread run only the probe
    # window.  Reserving everything up front would ask node 1 for nine pages
    # it may not have for one A/B cell that needs one.

    runner_dir = os.path.join(LOGDIR, f"rsf_bwlat_{a.stamp}_runner")
    os.makedirs(runner_dir, exist_ok=True)
    man = {"stamp": a.stamp, "phase": phase, "threads": a.threads,
           "short_ladder": a.short_ladder, "reps": a.reps, "hdm_node": a.hdm_node,
           "pool_windows": a.pool_windows, "probe_cha": a.probe_cha,
           "map_in": a.map_in, "ceiling": {"%s/%s/%s" % k: v
                                            for k, v in CEILING.items()},
           "hugepages_1g_asfound": dict(_HP_ASFOUND),
           "msr_1a4_before": before, "cells": []}

    rc_worst = 0
    t_all = time.time()
    for i, c in enumerate(cells):
        print(f"\n[{i + 1}/{len(cells)}] {c.pressure} {c.probe} {c.arm} "
              f"{c.mem_kind} {c.group} -> {c.out}", flush=True)
        argv_i = probe_argv(c.pressure, c.probe, c.arm, c.mem_kind, c.group,
                            c.out, c.threads, a)
        node = a.hdm_node if c.mem_kind == "hdm" else DRAM_NODE
        try:
            reserve_1g(node, (a.pool_windows + 1) if c.arm in ("same", "diff") else 1)
        except SystemExit as e:
            print(str(e), file=sys.stderr)
            rc_worst = max(rc_worst, 2)
            break
        t = time.time()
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
        nrows = csv_rows(c.out)
        print(f"[{i + 1}/{len(cells)}] rc={rc} rows={nrows} in {el:.0f}s",
              flush=True)
        man["cells"].append({"pressure": c.pressure, "probe": c.probe,
                             "arm": c.arm, "mem_kind": c.mem_kind,
                             "group": c.group, "threads": c.threads,
                             "out": c.out, "argv": argv_i, "rc": rc,
                             "elapsed_s": el, "rows": nrows})
        rc_worst = max(rc_worst, rc)
        if rc == 130:
            print("[run] INTERRUPTED -- stopping the campaign", file=sys.stderr)
            break
        want = len([x for x in c.threads.split(",") if x]) * a.reps
        if nrows < want:
            print(f"REFUSED: {c.out} produced {nrows} of {want} cells. The probe "
                  f"refused or aborted -- read its stderr above -- and the "
                  f"campaign is stopping rather than repeating it.",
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
        print(f"WARNING: MSR 0x1a4 is {after}, was {before}. Fix by hand:\n"
              f"    sudo wrmsr -a 0x1a4 {before[0] if before else '0x20'}",
              file=sys.stderr)
    print(f"\n[done] {len(man['cells'])} runs, {man['elapsed_s'] / 60:.0f} min, "
          f"rc_worst={rc_worst}")
    print(f"[done] manifest {runner_dir}/runner.json")

    # The BMC SEL: a 31-core write stream to HDM is a new construction (ds
    # section 9 item 6).  Printed, never interpreted here.
    try:
        sel = subprocess.run(["ipmitool", "sel", "list"], capture_output=True,
                             text=True, timeout=60).stdout.strip().splitlines()
        print("[sel] last 5 entries:")
        for line in sel[-5:]:
            print("    " + line)
    except Exception as e:                      # noqa: BLE001
        print(f"[sel] ipmitool unavailable: {e}")

    uid = os.environ.get("SUDO_UID")
    gid = os.environ.get("SUDO_GID")
    if uid and gid:
        # LOGDIR itself too: the reducer, running as the invoking user, has to
        # create its analysis directory beside the runs.
        try:
            os.chown(LOGDIR, int(uid), int(gid))
        except OSError:
            pass
        for d in [c.out for c in cells] + [runner_dir]:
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

    if not a.no_reduce and rc_worst != 130:
        user = os.environ.get("SUDO_USER")
        ph = "p0" if a.phase0 else ("p2" if a.phase2 else "p1")
        cmd = [sys.executable, REDUCER, "--stamp", a.stamp, "--phase", ph,
               "--root", REPO]
        if user:
            cmd = ["sudo", "-u", user, "-H"] + cmd
        print("\n[reduce] " + " ".join(cmd), flush=True)
        subprocess.call(cmd)
        if a.phase0:
            print("\n[phase0] read the gate table above against ds section 4.3; "
                  "then paste into this file:\n"
                  "    PROBE_CHA = \"<cha_x from any p0 manifest>\"\n"
                  "    CEILING = {(pressure, arm, 'hdm'): <ach_total_gib_s at N=31>, ...}")
    return rc_worst


def selftest():
    """No hardware, no root: the run lists and the argv shape."""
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
        map_in = "/tmp/map.txt"
        probe_cha = "auto"
        stamp = "S"
        short_ladder = SHORT_LADDER
        pool_windows = 8
        hdm_node = 2
        threads = LADDER
        lines = []
        groups = []

    rungs = [int(x) for x in LADDER.split(",")]
    check(rungs == sorted(rungs) and rungs[0] == 0 and rungs[-1] == 31,
          "the ladder must ascend 0..31")
    c1 = phase1_cells(A)
    check(len({(c.pressure, c.probe, c.arm) for c in c1}) == 4 * len(PRESSURES), "twelve lines")
    check(len(c1) == 4 * len(PRESSURES) * (len(FULL_GROUPS) + len(SHORT_GROUPS)),
          "phase 1 run count (tor_drd is full under rd_ls, short under wr_rs / st_rs)")
    check(len(set(c.out for c in c1)) == len(c1), "run dirs collide")
    c0 = phase0_cells(A)
    check(len(c0) == 15, "phase 0 is fifteen runs")
    check(sum(1 for c in c0 if c.arm == "spread" and c.mem_kind == "hdm") == 3,
          "three HDM spread controls")
    check(any(c.mem_kind == "dram" and c.group == "tor_cxl_ia" and c.arm == "spread"
              for c in c0), "the CXL_MEM_ACC A/B has a DRAM spread cell")
    c2 = phase2_cells(A)
    check(len(c2) == 36 and all(c.mem_kind == "dram" and c.threads == SHORT_LADDER
                                for c in c2), "phase 2 is 36 DRAM runs on the short ladder")
    try:
        av = probe_argv("rd_ls", "wr_rs", "same", "hdm", "occ", "/tmp/o", LADDER, A)
    except OSError:
        av = None                      # not on the rig: park_cpus reads sysfs
    if av:
        check(av[av.index("--host-node") + 1] == "0", "wr_rs probe on node 0")
        check(av[av.index("--press-node") + 1] == "1", "rd_ls pressure on node 1")
        check("--interf-group" in av, "cross-socket needs the park pool")
    av2 = probe_argv("wr_rs", "wr_rs", "diff", "hdm", "occ", "/tmp/o", LADDER, A)
    check("--interf-group" not in av2, "same socket, no park pool")
    check(av2[av2.index("--pressure-dir") + 1] == "wb", "wr_rs is wb")
    check(av2[av2.index("--ws-per-core") + 1] == "256K", "family pool: tiny stripe")
    av3 = probe_argv("rd_ls", "rd_ls", "spread", "hdm", "occ", "/tmp/o", "31", A)
    check(av3[av3.index("--ws-per-core") + 1] == "128M", "spread: 128M stripes")
    pats = RIG_BINS.pattern.replace("^(", "").replace(")$", "").split("|")
    check(all(len(x) <= 15 for x in pats), "RIG_BINS longer than comm's 15 bytes")
    print("selftest: ok" if not bad else "selftest: FAILED (%d)" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
