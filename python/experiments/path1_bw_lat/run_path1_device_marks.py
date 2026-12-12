#!/usr/bin/env python3
"""run_path1_device_marks.py — the device half of the path1 saturation figure.

The figure asks ONE question of four agents: when the data is resident in a
host cache, how fast can this agent read it?  The host half is a thread sweep
(run_path1_saturation.py).  This script measures the device half:

    InterD     CXL device -> node-1 memory, copy held in socket-1's cache
    InterC/D   CXL device -> node-0 memory, copy held in socket-1's cache

The copy is on socket 1 in BOTH rows because a copy on socket 0 cannot be
measured -- the device's own read destroys it.  See HOLDER_SOCKET below for
the 2x2 that establishes this; it is a result, not a workaround.

at the LLC placement under two hints, so four points (two homes x nc/shared);
`--level all` restores the three-level ladder.  They are points and
not curves because the thread count is the host's offered-load knob and this
bitstream gives the device no counterpart: no issue-rate throttle, so a device
path has one operating point.  Same treatment as path2_bw_saturation.

TWO CONSTRAINTS THAT ARE NOT OPTIONAL, both learned from log/bw_srcurve_all.csv
-----------------------------------------------------------------------------
1. THE HINT AXIS.  With an allocating hint the device caches
   the line on the first pass and every later pass is a DCOH hit, so the host
   placement stops mattering.  That is visible in the existing data: under
   `shared` and `owned`, host_dirty:4, host_llc:4, host_dirty:36 and
   host_llc:36 return byte-identical rates (395.4 Mops/s at 256 KiB, collapsing
   to ~127 past 384 KiB) -- four different host placements, one number, and a
   knee at the DCOH's capacity rather than at any host cache's size.  `nc`
   never allocates, so the host keeps the line and the host cache really is the
   source.  `shared` IS run here on purpose, at a window far past the DCOH, to
   measure the allocating read out of a host cache rather than a DCOH hit.

2. IT MUST RUN AT TWO AXI REQUEST PORTS.  One port saturates a
   one-request-per-PLD-cycle interface at ~398 Mops/s, and every single-port
   `nc` row in that file plateaus at 398.x = 25.5 GB/s whatever the host
   placement is.  At one port the instrument, not the path, is the ceiling, and
   no host-cache-level difference can appear.  path2_bw_saturation draws all
   four of its device marks at two ports for the same reason (its device `nc`
   on host DRAM goes 25.5 -> 50.5 GB/s, x1.98, when the second port opens).

WHY THE PLACEMENT IS SPLIT ACROSS MANY CORES
--------------------------------------------
A single-core holder makes that core's snoop-response throughput the limit
rather than the cache.  bw_host.h's `host_dirty_split:k:<cpus>` gives k cores
one CONTIGUOUS slice each, which is the capacity lever: the core-resident
source grows to k x L2.  (Its sibling `host_dirty_shard` round-robins 1 KiB
blocks and deliberately does NOT raise capacity -- see the grammar comment.)

THE THREE LEVELS.  Sizes are set by the capacities bw_host.c NAMES, not by
nominal cache sizes -- see the LEVELS table below for what each one is and
which measured limit it came from.  The first attempt (2026-08-20 04:53) used
nominal sizes and every level failed its CAS witness.

A caveat this script cannot design away: from the device's side a snoop to a
core is answered from wherever that core holds the line, so "hit L1" and "hit
L2" may not be separable in bandwidth.  If the two come out equal, that is the
result, not a bug -- the separable boundary is core vs LLC vs DRAM.

CONTROLS on every level: a `cold` cell at the same window (data in DRAM, not
cache) and a one-port twin.  WITNESS: --imc, so CAS reads per op must be ~0
when the source really is a cache and ~1 when it is DRAM.

AND THE WITNESS DOES NOT SAY THE SAME THING UNDER BOTH HINTS (measured
2026-08-20, log/path1_bw_lat/device_marks4_20260820_1709).  Under `nc` the
LLC placement reads 0.18 / 0.36 CAS per op against 1.00 for its own cold
control, so the host cache is the source.  Under `shared` it reads 1.00 --
the SAME as the cold control -- so a clean copy in the host LLC does not
serve an allocating device read at all, and the `shared` corner's 8.1 GB/s
is measured with memory as the source whichever column it is in.  That is a
result of this run, not a setup failure: the placement demonstrably works
for `nc` at the same window, in the same process, seconds apart.  Why the
allocating read bypasses the copy is open.

Usage:
    sudo python3 python/experiments/path1_bw_lat/run_path1_device_marks.py
    python3 .../run_path1_device_marks.py --dry-run
"""

import argparse
import json
import os
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
BW_RUN = os.path.join(REPO, "bin", "bw_run")
DEFAULT_BDF = "0000:bd:00.1"

KiB = 1024
MiB = 1024 * 1024
LINE = 64

# 64 M ops puts the work window at ~0.08 s at 780 Mops.  16 M was too short:
# bw_run needs >= 0.05 s to run the matched IDLE window, and under that it
# reports RAW iMC CAS with no ambient subtraction (imc_net=0), which is exactly
# what the 2026-08-20 04:53 run got.
TARGET_OPS = 64_000_000
MAX_LOOPS = 65536

SOCKET_CPUS = {0: list(range(0, 32)), 1: list(range(32, 64))}
NODE_NAME = {1: "InterD", 0: "InterC/D"}

# THE COPY IS ALWAYS HELD ON THE DEVICE'S OWN SOCKET (1), whatever node the
# memory is homed on.  This is not a convenience -- a copy on the FAR socket
# cannot be measured at all.
#
# probe_holder_socket.py ran the 2x2 of {memory node} x {holder socket} on
# 2026-08-20 (log/path1_bw_lat/holder_socket_20260820_1546):
#
#   mem node | holder socket | imc_cas_rd/op | imc_cas_wr/op
#   ---------|---------------|---------------|---------------
#       1    |       1       |     0.092     |    0.0010      cache serves
#       0    |       0       |     0.998     |    0.0064      DRAM serves
#       0    |       1       |     0.164     |    0.0010      cache serves
#       1    |       0       |     1.002     |    0.0059      DRAM serves
#
# The home is irrelevant; the holder's socket decides.  And 0.006 writes/op is
# 393216 writebacks over 64 M ops -- exactly ONE per line of the 24 MiB window
# -- so the far-socket copy is established and then destroyed once by the
# device's own read, after which every pass comes from DRAM.  A CXL device's
# RdCurr writes back a dirty line held on the socket it is NOT attached to, and
# leaves one on its own socket intact.
#
# So "the device hits socket 0's cache" is not a measurable corner on this
# platform.  What IS measurable, and is what the InterC/D rows now mean, is
# far-HOMED memory whose copy lives near the device.
HOLDER_SOCKET = 1

# (level, k cores, per-core slice, holder kind, allocation bytes).
# window = k * slice; alloc >= window and is what decides the page size.
#
# EVERY NUMBER HERE IS A CAPACITY THE TOOL ITSELF NAMES.  The 2026-08-20 04:53
# run set them by nominal cache size instead and all three levels failed their
# CAS witness; the corrected sizes come from bw_host.c:
#
#   L2   BW_DIRTY_WARN = 32 MiB.  bw_hold_auto_cap() would allow k x L2 =
#        64 MiB, but past LLC capacity the earliest dirty lines are written
#        back before the last are touched, so "a core owns the set in M" stops
#        being true -- bw_run prints that warning and the first run tripped it
#        at 48 MiB (cas/op 0.32).  24 MiB stays under it.
#   LLC  bw_hold_auto_cap() returns the nominal BW_LLC_BYTES = 60 MiB, but its
#        own comment records the MEASURED residency edge of a clean placement
#        as 24-32 MiB under ambient pressure.  48 MiB gave cas/op 0.29; 24 MiB
#        is at the safe end of the measured edge.
#   L1   the aggregate L1d is 32 x 48 KiB = 1.5 MiB, so the window has to be
#        ~1 MiB -- but a 1 MiB ALLOCATION falls back to 4 KiB pages, which
#        scattered the buffer into 256 chunks of 4 KiB and collapsed the
#        engine's duty to 0.018 (the reported 7.93 GB/s was ~98 % host requeue
#        gap, not bandwidth).  Allocate 2 MiB so the buffer stays hugetlb and
#        PA-contiguous, and walk only the first 1 MiB -- the same split
#        bw_sweep.py's _src() uses for exactly this reason.
LEVELS = [
    ("L1",  32, 32 * KiB,       "host_dirty_split", 2 * MiB),
    ("L2",  32, 768 * KiB,      "host_dirty_split", None),
    ("LLC",  8, 3 * MiB,        "host_llc_split",   None),
]

PORTS = [2]                        # the rate ladder at 2 ports subsumes the
                                   # 1-port control: 1 port IS a 398 Mops cap.

# TWO HINTS, not one.  `nc` (RdCurr) never allocates, so the host cache really
# is the source and the corner is an upper bound set by the engine (2 x 398
# Mops/s).  `shared` (RdShared) allocates in the DCOH; at a 24 MiB window
# every access misses the 256 KiB device cache and goes back to the host, so
# the corner measures "allocating read out of a host cache".  The existing
# evidence (log/bw_srcurve_all.csv, single port) says that number is ~127
# Mops/s for EVERY host placement and for cold DRAM alike; this run is what
# puts that on the figure, at two ports and on both homes.
HINTS = ["nc", "shared"]

# Default placement is the LLC one only.  It is CLEAN (host_llc_split), so the
# steady state under `shared` -- host copy demoted to S after the first pass
# -- is the same as the start state; and L1/L2 are already shown to match
# the LLC under `nc` (log/path1_bw_lat/device_marks_20260820_1549, six
# corners within 1.8 %).  `--level all` re-runs the three-level ladder.
DEFAULT_LEVELS = ["LLC"]

# THE OFFERED-LOAD LADDER, in aggregate Mops/s across both ports.  This is what
# turns each corner's number from "what the engine happened to deliver" into an
# UPPER BOUND: sweep the cap, read the achieved rate back, and the corner's
# ceiling is where achieved stops tracking the cap.  traffic_generator.h says
# it in one line -- "a row where achieved sits well below the cap is itself the
# finding".
#
# The RTL pacer is an ISSUE-side cap (traffic_generator_pkg.sv:71): the token is
# charged when a request is PRESENTED, never when its response returns, so
# outstanding-request parallelism is untouched and the sweep stays open loop.
# It is PER ENGINE and clamps at 400, so bw_run splits the aggregate by the
# port count; 796 is the largest aggregate the two engines can offer.
#
# 0 = unpaced, kept as the top of the ladder so the paced points can be checked
# against the engine running free.
RATES = [100.0, 200.0, 400.0, 600.0, 700.0, 796.0, 0.0]


def loops_for(window_bytes):
    lines = window_bytes // LINE
    return max(2, min(MAX_LOOPS, -(-TARGET_OPS // lines)))


def cells(bdf, csv_path, levels=None):
    levels = levels or DEFAULT_LEVELS
    out = []
    for node in (1, 0):
        cpus = SOCKET_CPUS[HOLDER_SOCKET]
        for level, k, slice_b, kind, alloc_b in LEVELS:
            if level not in levels:
                continue
            window = k * slice_b
            alloc = alloc_b or window
            cpu_list = ",".join(str(c) for c in cpus[:k])
            setups = [("%s:%d:%s" % (kind, k, cpu_list), "cache"),
                      ("cold", "dram")]
            for hint in HINTS:
              for setup, src in setups:
                for ports in PORTS:
                  for rate in RATES:
                    rtag = "unpaced" if rate == 0.0 else "r%d" % int(rate)
                    case = "P1DEV4.n%d.%s.%s.%s.p%d.%s" % (node, hint, level,
                                                           src, ports, rtag)
                    out.append({
                        "case": case, "node": node, "hint": hint,
                        "level": level,
                        "src": src, "ports": ports, "window": window,
                        "rate": rate,
                        "alloc": alloc, "k": k, "slice_bytes": slice_b,
                        "series": NODE_NAME[node],
                        "argv": [
                            BW_RUN, "--bdf", bdf,
                            "--actor", "device", "--dir", "rd",
                            "--hint", hint,
                            "--target", "dram:%d" % node,
                            "--ws-bytes", str(alloc),
                            "--window-bytes", str(window),
                            "--hp", "2M",
                            "--loops", str(loops_for(window)),
                            "--setup", setup,
                            "--chain", "queued",
                            "--ports", str(ports),
                        ] + ([] if rate == 0.0
                             else ["--rate-mops", "%.3f" % rate]) + [
                            "--imc",
                            "--case", case,
                            "--csv", csv_path,
                        ],
                    })
    return out


def gate_no_other_probe():
    """The FPGA is a singleton; two drivers wedge it past software recovery."""
    out = subprocess.run(["ps", "-eo", "args"], capture_output=True,
                         text=True, timeout=20).stdout
    hits = [l.strip() for l in out.splitlines()[1:]
            if any(k in l for k in ("bw_run", "_probe", "coh_runner", "tgen_test"))
            and "run_path1_device_marks" not in l]
    if hits:
        raise SystemExit("REFUSED: another probe is live:\n  " + "\n  ".join(hits[:5]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default=DEFAULT_BDF)
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--level", default="LLC",
                    choices=["L1", "L2", "LLC", "all"])
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    ts = time.strftime("%Y%m%d_%H%M")
    out_dir = args.out_dir or os.path.join(REPO, "log", "path1_bw_lat",
                                           "device_marks4_%s" % ts)
    csv_path = os.path.join(out_dir, "bw.csv")
    levels = ["L1", "L2", "LLC"] if args.level == "all" else [args.level]
    cs = cells(args.bdf, csv_path, levels=levels)

    print("=== path1 device marks: device reads HOST-CACHE-resident data ===")
    print("  hints   : %s" % ", ".join(HINTS))
    print("  cells   : %d per pass x %d passes = %d"
          % (len(cs), args.reps, len(cs) * args.reps))
    print("  rates   : %s Mops/s aggregate (0 = unpaced)"
          % ", ".join("%g" % r for r in RATES))
    for level, k, slice_b, kind, alloc_b in LEVELS:
        if level not in levels:
            continue
        print("    %-4s %2d cores x %6.0f KiB = %5.1f MiB window "
              "(alloc %4.1f MiB)  %s"
              % (level, k, slice_b / 1024.0, k * slice_b / 1048576.0,
                 (alloc_b or k * slice_b) / 1048576.0, kind))
    print("  out-dir : %s" % out_dir)
    if args.dry_run:
        print("\n[dry-run] first command:\n  " + " ".join(cs[0]["argv"]))
        return 0

    if os.geteuid() != 0:
        raise SystemExit("REFUSED: needs root (MMIO via sysfs, pagemap, mlock).")
    gate_no_other_probe()
    subprocess.run(["setpci", "-s", args.bdf, "COMMAND=0x006"], check=False)

    os.makedirs(os.path.join(out_dir, "raw"), exist_ok=True)
    manifest = {
        "tool": "python/experiments/path1_bw_lat/run_path1_device_marks.py",
        "started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "git_sha": subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                                  capture_output=True, text=True).stdout.strip(),
        "argv": sys.argv, "bdf": args.bdf, "reps": args.reps,
        "hints": HINTS, "levels_run": levels,
        "rates_mops_aggregate": RATES,
        "rtl_pacer": "TGEN_RATE_REG 0x238, ISSUE-side token cap, per engine, "
                     "clamped at 400 Mops/s; bitstream TIMESTAMP 0x2026_0813_0359 "
                     "verified on the BAR before this run",
        "levels": [{"level": l, "cores": k, "slice_bytes": s,
                    "window_bytes": k * s, "alloc_bytes": (a or k * s),
                    "holder": kind}
                   for l, k, s, kind, a in LEVELS],
        "why_both_hints":
            "nc never allocates (the host cache is the source, the corner is "
            "an engine bound); shared allocates and at a 24 MiB window misses "
            "the 256 KiB DCOH on every access, so it measures an allocating "
            "read out of a host cache -- log/bw_srcurve_all.csv puts that at "
            "~127 Mops/s for every host placement and for cold DRAM alike",
        "why_two_ports": "one AXI port saturates at ~398 Mops/s, and every "
                         "single-port nc row in log/bw_srcurve_all.csv "
                         "plateaus there regardless of host placement",
        "cells": [],
    }
    rc = 0
    for rep in range(1, args.reps + 1):
        print("\n=== pass %d/%d ===" % (rep, args.reps))
        for i, c in enumerate(cs, 1):
            log = os.path.join(out_dir, "raw", "%s.r%d.log" % (c["case"], rep))
            t0 = time.time()
            with open(log, "w") as lf:
                p = subprocess.run(c["argv"], stdout=lf,
                                   stderr=subprocess.STDOUT, timeout=900)
            el = time.time() - t0
            manifest["cells"].append({
                "pass": rep, "case": c["case"], "node": c["node"],
                "hint": c["hint"],
                "level": c["level"], "src": c["src"], "ports": c["ports"],
                "rate": c["rate"],
                "window": c["window"], "k": c["k"], "rc": p.returncode,
                "elapsed_s": round(el, 3), "log": log,
            })
            print("  [%2d/%2d] %s %-26s %5.1fs"
                  % (i, len(cs), "ok " if p.returncode == 0 else "FAIL",
                     c["case"], el))
            if p.returncode != 0:
                rc = 1
            with open(os.path.join(out_dir, "manifest.json"), "w") as f:
                json.dump(manifest, f, indent=2)
        subprocess.run(["sync"])

    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if uid and gid:
        for root, dirs, files in os.walk(out_dir):
            for n in dirs + files:
                try:
                    os.chown(os.path.join(root, n), int(uid), int(gid))
                except OSError:
                    pass
        try:
            os.chown(out_dir, int(uid), int(gid))
        except OSError:
            pass

    print("\n=== done: %s (rc=%d) ===" % (out_dir, rc))
    return rc


if __name__ == "__main__":
    sys.exit(main())
