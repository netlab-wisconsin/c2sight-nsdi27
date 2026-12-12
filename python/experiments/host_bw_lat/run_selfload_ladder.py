#!/usr/bin/env python3
"""
File: python/experiments/host_bw_lat/run_selfload_ladder.py
Author: Peichen Guo

THE HOST SELF-LOAD THREAD LADDER, driven end to end.
Design spec (methodology authority):
    doc/specs/2026-09-03-host-selfload-threads-ds.zh.md
Execution sheet:
    doc/specs/2026-09-03-host-selfload-threads-plan.zh.md
Results:
    doc/opened_issues/host_selfload/README.md

WHAT IT RUNS.  bin/host_bw_lat_probe --threads: N pressure threads run flat
out, one probe thread runs the SAME kernel one line at a time, and every probe
line lands on ONE CHA.  There is no pacer, so there is no target bandwidth and
no pacing gate; the x axis is what the threads delivered.  Three kernels
(rd / nt / wb) x two arms (P2 = S1 cores -> S1 DRAM, P4 = S1 cores -> S0 DRAM)
x the counter groups of ds section 4.2.

WHY IT REPLACES run_wr_ladder.py FOR NEW DATA.  The paced ladder sets the load
with a wave pacer, and a rung below the ceiling is then half a period at full
rate and half a period idle.  The probe's p50 there measures the probability of
landing inside a burst, not the depth of a queue.  The `--targets` mode is still
in the probe and in run_wr_ladder.py so every earlier run reproduces; it takes
no new data.

DANGEROUS ACTIONS THIS SCRIPT OWNS (ds section 9):
  1. The box has ONE rig.  A tenant census plus an flock on the shared lock,
     and the lock file is opened in APPEND mode -- it carries a hand-written
     history that a "w" open would destroy.
  2. The prefetchers.  The probe brackets MSR 0x1a4 itself; this script records
     it before and after and SHOUTS if the two differ.
  3. The 1 GiB hugepage.  The probe borrows ONE and returns it.  This script
     never touches nr_hugepages -- the device walker draws from the same pool.
  4. The CHA table is per boot.  The probe records map_sha and boot_id; this
     script refuses to start if --map-in does not exist.

REV 2 (ds 2026-09-03 rev 2, 2026-09-04; execution sheet
doc/specs/2026-09-04-selfload-consistent-traffic-plan.zh.md).  New runs pass
`--stripe-split pool --ws-per-core 256M`: the pressure pool (256 MiB x 31 =
7.75 GiB) is re-split among the N released workers at every rung, so the
rung's footprint is the pool whatever N is and a looping read cannot re-hit
the LLC.  Rev 1's fixed 128 MiB stripes let 5-21 % of the low-rung reads be
served on chip (results doc section 7), and the probe now GATES `cas_rd`/op on
the read kernel under `pool`.  Phase 0 is redefined for rev 2: `rd`, BOTH
arms, N in {0, 1, 4, 31}, `occ` only -- it asks one new question (does the
pool split reach DRAM at N = 1?) and arms CEILING for both arms.

Usage:
    sudo python3 python/experiments/host_bw_lat/run_selfload_ladder.py --phase0
    sudo python3 python/experiments/host_bw_lat/run_selfload_ladder.py
    python3  python/experiments/host_bw_lat/run_selfload_ladder.py --selftest
"""

import argparse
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
LOGDIR = os.path.join(REPO, "log", "host_bw_lat")
# The SHARED lock, not a per-experiment one: the thing being locked is the box.
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")
REDUCER = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                       "reduce_selfload_ladder.py")

# The measured PA->CHA table.  Valid for ONE boot; the probe records its digest
# and this boot's id in every manifest, and doc/opened_issues/imc_pa_mapping
# says how to re-measure it after a reboot.
DEFAULT_MAP = os.path.join(
    REPO, "log", "addr_map", "nail_mnode3_final_20260822_034525",
    "addr_map.txt")

# ds section 4.1.  Dense at the bottom because the knee is expected in the
# low teens; 31 is every pressure core the socket has beside the probe's.
LADDER = "0,1,2,3,4,6,8,10,12,16,20,24,31"

# ds section 4.2.  One occupancy event can only sit in counter 0, so one group
# is one run; the tid'd pair (tor_own / irq_own) additionally may not share a
# run with anything else, because FILTER0 is per box and not per counter.
GROUPS = {
    ("rd", "s1mem"): ["occ", "ingress", "tor_drd", "tor_own", "irq_own"],
    ("rd", "s0mem"): ["occ", "ingress", "tor_drd", "tor_own", "irq_own",
                      "torq_remote"],
    ("wb", "s1mem"): ["occ", "ingress", "tor_clflush", "tor_rfo",
                      "tor_own", "irq_own"],
    ("wb", "s0mem"): ["occ", "ingress", "tor_clflush", "tor_rfo",
                      "tor_own", "irq_own", "torq_remote", "torq_wbq"],
    ("nt", "s1mem"): ["occ", "ingress", "tor_wcilf", "tor_own", "irq_own"],
    ("nt", "s0mem"): ["occ", "ingress", "tor_wcilf", "tor_own", "irq_own",
                      "torq_wbq", "torq_remote"],
}

# THE PHASE-0 TOP-RUNG BANDWIDTH, GiB/s, per (kernel, arm).  Empty until a
# phase-0 run has measured it; the operator pastes the numbers phase 0 prints,
# exactly as the paced ladder's CEILING table was filled in.  While it is empty
# the top-rung half of gate G-press is UNARMED and every top-rung cell says so
# (`g_press_top=off` in its notes) rather than silently passing.
# P2 measured by phase 0 of 2026-09-03 (log/host_bw_lat/selfload_*_s1mem_
# 20260903_204710_p0_occ, N = 31, achieved_total including the probe's share).
# P4 is deliberately absent: the ds runs phase 0 on P2 only, so there is no
# measured far-path number to gate against and the far runs say
# `g_press_top=off` rather than being gated on a guess.
# REV 2 (2026-09-04): EMPTY AGAIN.  The three P2 values phase 0 of 2026-09-03
# measured (rd 125.55, nt 101.56, wb 16.05 GiB/s) were taken with rev 1's fixed
# 128 MiB stripes; under `--stripe-split pool` the top rung is a different
# footprint and must be re-measured.  Rev 2's phase 0 runs `rd` on BOTH arms
# and prints the two numbers to paste here; `nt` / `wb` stay unarmed
# (`g_press_top=off`) unless the operator runs them through phase 0 as well.
# Rev-2 phase 0, stamp 20260904_p0rev2 (rd, occ, N = 31, delivered total
# including the probe's share, --stripe-split pool --ws-per-core 256M).
CEILING = {
    ("rd", "s1mem"): 124.94,
    ("rd", "s0mem"): 89.40,
}

# The ds's kernel names are the vocabulary; the probe's --pressure-dir spelling
# predates them and `wr` is the ds's `nt`.  Translated in exactly one place.
PRESS_DIR = {"rd": "rd", "nt": "wr", "wb": "wb"}
MEMNODE = {"s1mem": 1, "s0mem": 0}
PATHNAME = {"s1mem": "P2 (S1 cores -> S1 DRAM)",
            "s0mem": "P4 (S1 cores -> S0 DRAM)"}
KERNELS = ["rd", "nt", "wb"]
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
    """Wait until no rig binary has been seen for @clear_s seconds."""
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


# ------------------------------------------------------------------ run list
def probe_argv(kernel, arm, group, out, threads, a):
    """The exact argv for one run. One group, one arm, one kernel."""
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
            "--cha-group", group]
    # G-press's top-rung half (ds section 5.2): armed only when phase 0 has
    # said what this kernel and arm can deliver.  Written by the operator, the
    # way the paced ladder's CEILING table was -- there is no way for a phase-1
    # process to know a number a phase-0 process measured.
    c = CEILING.get((kernel, arm))
    if c:
        argv += ["--ceiling-gib-s", "%g" % c]
    if a.chunk_bytes:
        argv += ["--chunk-bytes", a.chunk_bytes]
    if a.ws_per_core:
        argv += ["--ws-per-core", a.ws_per_core]
    # ALWAYS passed, `fixed` included, so a run's manifest argv says which
    # shape it was without the reader having to know the probe's default.
    argv += ["--stripe-split", a.stripe_split]
    return argv


def run_dir(kernel, arm, stamp, group, phase0):
    """ds section 7.1. The p0 marker is an INFIX so a phase-0 directory sorts
    beside its phase-1 siblings instead of into a family of its own."""
    tag = "p0_" if phase0 else ""
    return os.path.join(LOGDIR,
                        f"selfload_{kernel}_{arm}_{stamp}_{tag}{group}")


# Rev 2's phase-0 ladder (ds section 4.3 rev 2): the parked rung, the WORST
# rung for the pool split (one worker owns the whole pool and is the only one
# filling the LLC), one mid rung, and the top.
PHASE0_LADDER = "0,1,4,31"


def phase0_cells(a):
    """ds section 4.3 REV 2: `rd` on BOTH arms, N in {0, 1, 4, 31}, 1 rep,
    `occ` only -- two runs, ~6 minutes.  It asks ONE new question, does the
    pool split put every pressure read in DRAM at N = 1 (`g_cas rd=` in the
    notes; the probe gates it), and arms CEILING for both arms.

    Rev 1's phase 0 (P2, three kernels, N in {0, 31}, seven to nine runs)
    answered family purity, X counting, the completion witnesses, G-fence and
    COV; none of those depend on how the stripe is cut, so it is not repeated
    (results doc section 3)."""
    cells = [("rd", arm, "occ") for arm in ARMS]
    return [(k, arm, g, run_dir(k, arm, a.stamp, g, True)) for k, arm, g in cells]


def phase1_cells(a):
    """ds section 4.4: kernel outer, P2 before P4, groups in the ds's order."""
    kernels = [k for k in a.kernels.split(",") if k]
    arms = [x for x in a.arms.split(",") if x]
    cells = []
    for k in kernels:
        for arm in arms:
            groups = GROUPS[(k, arm)]
            if a.own_groups == "tor_own":
                # ds section 11 item 9: if phase 0 passed G-own and G-cha 3 at
                # BOTH rungs, the two own-window groups agree and one of them
                # is enough. Twelve runs become six.
                groups = [g for g in groups if g != "irq_own"]
            for g in groups:
                cells.append((k, arm, g, run_dir(k, arm, a.stamp, g, False)))
    return cells


# ------------------------------------------------------------------ main
def main_parser():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[3])
    p.add_argument("--kernels", default=",".join(KERNELS))
    p.add_argument("--arms", default=",".join(ARMS))
    p.add_argument("--threads", default=LADDER,
                   help="the rung list: pressure thread counts")
    p.add_argument("--reps", type=int, default=3)
    p.add_argument("--stamp", default=time.strftime("%Y%m%d_%H%M%S"))
    p.add_argument("--sample-window-s", default="2")
    p.add_argument("--warmup-s", default="2")
    p.add_argument("--samples", default="16000",
                   help="a FLOOR for the solo pass, not a cap: the probe is "
                        "unthrottled in threads mode")
    p.add_argument("--chunk-bytes", default="")
    p.add_argument("--ws-per-core", default="256M",
                   help="per-worker share of the pool; x 31 workers is the "
                        "pool (rev 2 default 256M -> 7.75 GiB)")
    p.add_argument("--stripe-split", default="pool",
                   choices=["fixed", "pool"],
                   help="pool = rev 2 (the whole pool re-split per rung); "
                        "fixed = rev 1's shape, for reproducing old runs only")
    p.add_argument("--map-in", default=DEFAULT_MAP)
    p.add_argument("--probe-cha", default="auto")
    p.add_argument("--own-groups", default="tor_own",
                   choices=["both", "tor_own"],
                   help="tor_own = the six-run reduction of ds section 11 "
                        "item 9 (rev 2 default: rev 1 showed neither tid "
                        "group can time the probe, tor_own is kept for the "
                        "G-own request-count check only); both = the ds's "
                        "37-run plan")
    p.add_argument("--clear-s", type=float, default=60.0)
    p.add_argument("--phase0", action="store_true")
    p.add_argument("--dry-run", action="store_true")
    p.add_argument("--no-reduce", action="store_true")
    p.add_argument("--selftest", action="store_true")
    return p


def main(argv=None):
    a = main_parser().parse_args(argv)

    if a.selftest:
        return selftest()

    cells = phase0_cells(a) if a.phase0 else phase1_cells(a)
    if a.phase0:
        a.reps = 1
        a.threads = PHASE0_LADDER

    print(f"[plan] {'phase 0' if a.phase0 else 'phase 1'}: {len(cells)} runs, "
          f"rungs {a.threads}, reps {a.reps}")
    for k, arm, g, out in cells:
        print(f"    {k:2s} {PATHNAME[arm]:26s} {g:12s} -> "
              f"{os.path.relpath(out, REPO)}")
    if a.dry_run:
        for k, arm, g, out in cells:
            print(" ".join(probe_argv(k, arm, g, out, a.threads, a)))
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
    lock.write(f"{os.getpid()} selfload_ladder "
               f"{'phase0' if a.phase0 else 'phase1'} {a.stamp} "
               f"{datetime.now(timezone.utc).isoformat()}\n")
    lock.flush()
    print(f"[rig] lock acquired (pid {os.getpid()})")
    wait_clear(a.clear_s)

    before = msr_1a4()
    print(f"[msr] 0x1a4 before the campaign: {before}")
    # A box that is ALREADY unprefetched was left that way by a killed run, and
    # every rung of this campaign would then be measured against a machine that
    # is not the one the earlier runs used -- silently, because the probe would
    # save 0x2f and "restore" it.  Refuse and say the fix.
    # BITS 0-3 ONLY, not 0x2f.  This box's AS-FOUND value is 0x20 -- bit 5, the
    # L2 AMP prefetcher, is disabled in its normal state (root CLAUDE.md), so
    # masking with 0x2f would refuse to start on a perfectly healthy machine.
    # A killed run leaves 0x2f, i.e. the four CLASSIC prefetchers off, and that
    # is what bits 0-3 detect.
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

    runner_dir = os.path.join(LOGDIR, f"selfload_{a.stamp}_runner")
    os.makedirs(runner_dir, exist_ok=True)
    man = {"stamp": a.stamp, "phase0": a.phase0, "threads": a.threads,
           "reps": a.reps, "kernels": a.kernels, "arms": a.arms,
           "map_in": a.map_in, "probe_cha": a.probe_cha,
           "own_groups": a.own_groups,
           "msr_1a4_before": before, "cells": []}

    rc_worst = 0
    t_all = time.time()
    for i, (k, arm, g, out) in enumerate(cells):
        print(f"\n[{i + 1}/{len(cells)}] {k} {PATHNAME[arm]} {g} -> {out}",
              flush=True)
        threads = a.threads
        argv_i = probe_argv(k, arm, g, out, threads, a)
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
        nrows = csv_rows(out)
        print(f"[{i + 1}/{len(cells)}] rc={rc} rows={nrows} in {el:.0f}s",
              flush=True)
        man["cells"].append({"kernel": k, "arm": arm, "group": g, "out": out,
                             "argv": argv_i, "rc": rc, "elapsed_s": el,
                             "rows": nrows})
        rc_worst = max(rc_worst, rc)
        if rc == 130:
            print("[run] INTERRUPTED -- stopping the campaign", file=sys.stderr)
            break
        # A REFUSED path inside the probe still exits 0 (exp_finish's contract,
        # shared with every other probe in the repo and not changed here), so
        # rc alone cannot tell a refusal from a run.  The ROW COUNT can: a
        # refusal writes none, and a sweep that aborted on three consecutive
        # cell failures writes fewer than it promised.  Both stop the campaign
        # -- 36 more runs of the same refusal is 3 hours of nothing.
        want = len([x for x in threads.split(",") if x]) * a.reps
        if nrows < want:
            print(f"REFUSED: {out} produced {nrows} of {want} cells. The probe "
                  f"refused or aborted mid-sweep -- read its stderr above -- "
                  f"and the campaign is stopping rather than repeating it.",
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
    if a.phase0:
        print("\n[phase0] After reading the gate table below, paste the top-rung "
              "bandwidths into CEILING at the top of this file to arm the "
              "second half of G-press for phase 1:")
        print("    CEILING = {")
        for arm in ARMS:
            print('        ("rd", "%s"): <ach_total_gib_s at N=31>,' % arm)
        print("    }")
    print(f"[done] manifest {runner_dir}/runner.json")

    # Hand the tree back to the user BEFORE reducing: matplotlib lives in the
    # user's --user site-packages and a root reduce cannot import it.
    uid = os.environ.get("SUDO_UID")
    gid = os.environ.get("SUDO_GID")
    if uid and gid:
        for _, _, _, out in cells:
            for root, dirs, files in os.walk(out):
                for n in dirs + files:
                    try:
                        os.chown(os.path.join(root, n), int(uid), int(gid))
                    except OSError:
                        pass
            try:
                os.chown(out, int(uid), int(gid))
            except OSError:
                pass
        for root, dirs, files in os.walk(runner_dir):
            for n in dirs + files:
                try:
                    os.chown(os.path.join(root, n), int(uid), int(gid))
                except OSError:
                    pass

    if not a.no_reduce and rc_worst != 130:
        user = os.environ.get("SUDO_USER")
        # Rev 2's phase 0 runs BOTH arms (rev 1's ran P2 only).
        red_arms = ARMS if a.phase0 else [x for x in a.arms.split(",") if x]
        for arm in red_arms:
            cmd = [sys.executable, REDUCER, "--stamp", a.stamp, "--arm", arm,
                   "--root", REPO]
            if a.phase0:
                cmd.append("--phase0")
            if user:
                cmd = ["sudo", "-u", user, "-H"] + cmd
            print("\n[reduce] " + " ".join(cmd), flush=True)
            subprocess.call(cmd)
        if a.phase0:
            phase0_gate_table(a.stamp, red_arms)
    return rc_worst


def phase0_gate_table(stamp, arms):
    """Rev 2's phase-0 verdict, read back from the reducer's summaries: the
    home iMC's read CAS per pressure read at every rung (the pool-split gate,
    >= 0.97 from the first loaded rung), the write CAS (does the far home
    write per line? -- D1's witness), and the delivered bandwidth (CEILING)."""
    import csv as _csv
    print("\n[phase0] rev-2 gate table (rd kernel; cas_rd_op >= 0.97 is the "
          "pool-split gate, N = 0 is the probe alone and not gated):")
    print("    %-6s %-3s %-12s %-10s %-10s %s" %
          ("arm", "N", "GiB/s", "cas_rd_op", "cas_wr_op", "nvalid"))
    for arm in arms:
        path = os.path.join(LOGDIR, f"selfload_{arm}_{stamp}_p0_analysis",
                            "selfload_summary.csv")
        if not os.path.exists(path):
            print(f"    {arm}: no summary at {path}")
            continue
        with open(path) as fh:
            for r in _csv.DictReader(fh):
                if r.get("kernel") != "rd":
                    continue
                print("    %-6s %-3s %-12s %-10s %-10s %s" %
                      (arm, r.get("threads"), r.get("ach_total_gib_s"),
                       r.get("cas_rd_op"), r.get("cas_wr_op"),
                       r.get("nvalid")))


def selftest():
    """No hardware, no root: the run list and the argv shape only."""
    bad = 0

    def check(c, msg):
        nonlocal bad
        if not c:
            bad += 1
            print("FAIL: %s" % msg)

    rungs = [int(x) for x in LADDER.split(",")]
    check(len(rungs) == 13, "ds section 4.1 fixes 13 rungs, got %d" % len(rungs))
    check(rungs[0] == 0 and rungs[-1] == 31, "ladder must run 0..31")
    check(rungs == sorted(rungs), "the ladder must ascend")
    check(len(set(rungs)) == len(rungs), "duplicate rung")

    # ds section 4.4: 5 + 6 + 6 + 8 + 5 + 7 = 37 runs.
    n = sum(len(GROUPS[(k, arm)]) for k in KERNELS for arm in ARMS)
    check(n == 37, "ds section 4.4 counts 37 phase-1 runs, got %d" % n)
    check(len(GROUPS[("rd", "s1mem")]) == 5 and
          len(GROUPS[("rd", "s0mem")]) == 6, "rd is 5 + 6")
    check(len(GROUPS[("wb", "s1mem")]) == 6 and
          len(GROUPS[("wb", "s0mem")]) == 8, "wb is 6 + 8")
    check(len(GROUPS[("nt", "s1mem")]) == 5 and
          len(GROUPS[("nt", "s0mem")]) == 7, "nt is 5 + 7")

    # One class window per kernel, and never another kernel's.
    check("tor_drd" in GROUPS[("rd", "s1mem")], "rd needs its DRd class")
    check("tor_clflush" in GROUPS[("wb", "s1mem")] and
          "tor_rfo" in GROUPS[("wb", "s1mem")], "wb needs CLFlush + RFO")
    check("tor_wcilf" in GROUPS[("nt", "s1mem")], "nt needs its WCiLF class")
    check("tor_drd" not in GROUPS[("nt", "s1mem")] and
          "tor_wcilf" not in GROUPS[("rd", "s1mem")],
          "a kernel must not carry another kernel's class window")
    # The two own-window algorithms, both arms, every kernel.
    for k in KERNELS:
        for arm in ARMS:
            check("tor_own" in GROUPS[(k, arm)] and
                  "irq_own" in GROUPS[(k, arm)],
                  "%s/%s is missing an own-window group" % (k, arm))
    # P4 needs the home side; P2 must not carry it (there is no remote hop).
    for k in KERNELS:
        check("torq_remote" in GROUPS[(k, "s0mem")],
              "%s P4 needs torq_remote" % k)
        check("torq_remote" not in GROUPS[(k, "s1mem")],
              "%s P2 must not carry a home-side group" % k)
    check("torq_wbq" in GROUPS[("wb", "s0mem")] and
          "torq_wbq" in GROUPS[("nt", "s0mem")],
          "the two write kernels need the home WBQ on P4")

    # The kernel-name translation: the ds's `nt` is the probe's `wr`.
    check(PRESS_DIR["nt"] == "wr", "nt must map to --pressure-dir wr")
    check(PRESS_DIR["rd"] == "rd" and PRESS_DIR["wb"] == "wb",
          "rd and wb map to themselves")

    class A:
        reps = 3
        sample_window_s = "2"
        warmup_s = "2"
        samples = "16000"
        chunk_bytes = ""
        ws_per_core = "256M"
        stripe_split = "pool"
        map_in = "/tmp/map.txt"
        probe_cha = "auto"
        stamp = "20260903_000000"
        arms = "s1mem,s0mem"
        kernels = "rd,nt,wb"
        own_groups = "both"

    av = probe_argv("nt", "s0mem", "tor_wcilf", "/tmp/o", LADDER, A)
    check("--targets" not in av, "the thread ladder must never pace")
    # REV 2: the pool split is passed explicitly, and the parser's defaults
    # are the rev-2 shape (a bare invocation must not silently re-run rev 1).
    check(av[av.index("--stripe-split") + 1] == "pool",
          "rev 2 runs must pass --stripe-split pool")
    check(av[av.index("--ws-per-core") + 1] == "256M",
          "rev 2's pool is 256M x 31")
    d = main_parser().parse_args([])
    check(d.stripe_split == "pool" and d.ws_per_core == "256M",
          "the parser's defaults must be rev 2's (pool, 256M)")
    check(d.own_groups == "tor_own", "rev 2 drops irq_own by default")
    check(125.55 not in CEILING.values(),
          "rev 1's fixed-stripe P2 ceiling must not arm a rev-2 run")
    # Rev 2's phase 0: rd, BOTH arms, occ only, four rungs.
    A.stamp = "S"
    p0 = phase0_cells(A)
    check(len(p0) == 2, "rev-2 phase 0 is two runs, got %d" % len(p0))
    check(sorted(x[1] for x in p0) == sorted(ARMS), "phase 0 runs both arms")
    check(all(x[0] == "rd" and x[2] == "occ" for x in p0),
          "phase 0 is rd / occ only")
    check([int(x) for x in PHASE0_LADDER.split(",")] == [0, 1, 4, 31],
          "phase-0 ladder is 0,1,4,31")
    check(av[av.index("--mem-node") + 1] == "0", "s0mem is --mem-node 0")
    check(av[av.index("--pressure-dir") + 1] == "wr", "nt is --pressure-dir wr")
    check(av[av.index("--threads") + 1] == LADDER, "the ladder is passed whole")
    check("--map-in" in av, "--map-in is mandatory")
    check("--victim-op" not in av,
          "the probe's op follows --pressure-dir; passing --victim-op would "
          "look like it could differ")
    av2 = probe_argv("rd", "s1mem", "occ", "/tmp/o", LADDER, A)
    check(av2[av2.index("--mem-node") + 1] == "1", "s1mem is --mem-node 1")
    # The ceiling gate is armed only from a measured phase-0 number, never
    # from a default: an unarmed gate says so, a wrong one rejects good cells.
    for kk, aa in list(CEILING):
        check(CEILING[(kk, aa)] > 0,
              "CEILING has a zero for %s/%s -- remove the entry instead" % (kk, aa))
    if not CEILING:
        check("--ceiling-gib-s" not in av2,
              "an empty CEILING table must not arm the top-rung gate")

    # ds section 11 item 9: the six-run reduction drops irq_own and nothing else.
    A.own_groups = "tor_own"
    c1 = phase1_cells(A)
    A.own_groups = "both"
    c2 = phase1_cells(A)
    check(len(c2) - len(c1) == 6,
          "dropping irq_own must remove exactly 6 runs, removed %d"
          % (len(c2) - len(c1)))
    check(all(g != "irq_own" for _, _, g, _ in c1), "irq_own survived the cut")

    # Directory naming: the p0 marker is an infix, and every run dir is unique.
    d0 = run_dir("rd", "s1mem", "S", "occ", True)
    d1 = run_dir("rd", "s1mem", "S", "occ", False)
    check(d0.endswith("selfload_rd_s1mem_S_p0_occ"), "phase-0 dir: %s" % d0)
    check(d1.endswith("selfload_rd_s1mem_S_occ"), "phase-1 dir: %s" % d1)
    check(len(set(x[3] for x in c2)) == len(c2),
          "two phase-1 runs share an output directory")

    # Every rig-binary alternative must survive ps(1)'s 15-byte truncation, or
    # the census silently never matches it.
    pats = RIG_BINS.pattern.replace("^(", "").replace(")$", "").split("|")
    check(all(len(x) <= 15 for x in pats),
          "a RIG_BINS alternative is longer than ps comm's 15 bytes")
    check("host_bw_lat_pro" in pats,
          "this campaign's own probe must be in the tenant census")
    # A pattern SHORTER than 15 bytes only matches if the binary's name is
    # that short: the regex is anchored, and ps truncates to exactly 15.  A
    # 14-byte prefix of an 18-byte name matches NOTHING and the census reads
    # "the rig is clear" while another campaign is running on it.
    import os as _os
    bindir = _os.path.join(REPO, "bin")
    if _os.path.isdir(bindir):
        names = sorted(_os.listdir(bindir))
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
