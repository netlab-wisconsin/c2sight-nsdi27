#!/usr/bin/env python3
"""run_wr_saturation.py -- the WRITE bandwidth ladders (work order 2026-09-02 E6).

Design doc: doc/specs/2026-09-02-wr-saturation-ds.zh.md
Results:    doc/opened_issues/wr_saturation/README.md

Four rows, one per paper path, all through bin/bw_run:

    host_dram   P2 (IntraC) / P4 (InterC): host cores write DRAM.
                Two kernels -- `nt` (full-line non-temporal store, one memory
                op per line) and `rfo` (ordinary store: RFO fetch + write-back,
                two).  --cold-pass, 512 MiB window, so every measured byte
                really goes to memory at any thread count.
    host_corem  P1 (IntraC) / P3 (InterC): host cores write lines held M in
                SIXTEEN OTHER cores.  Same holder placement as the c2c READ
                ladder this series has to sit beside, so the two differ only
                in direction.
    dev_corem   the same target, written by the CXL device: `nc_push` =
                ItoMWr, `nc` = WOWrInvF.
    dev_owned   ds rev 2 (§10): the same target, `owned` = RdOwnNoData -- the
                third D2H write opcode and the only one that ALLOCATES (the
                line stays Modified in the DCOH host cache).  Its own batches,
                so the rev 1 cells are never re-run, and it will not launch
                unless bin/bw_run carries the post-run host-cache flush.
    smoke       three cells of the dangerous one (device -> another core's M
                line, never driven in the bandwidth family before), to be read
                by a human before the campaign.

P2/P4 for the DEVICE is deliberately absent: it is already measured, in
doc/opened_issues/device_bw_ceiling/README.md, and re-running it would put two
answers to one question in the tree.

Why one pass per round on the core-M rows
-----------------------------------------
A write CONSUMES the state it measures even harder than a read does: after the
RFO the line belongs to the writer, so pass 2 is a write to its own L1 reported
under the M corner's name.  Every core-M cell is therefore
`--repeat-with-setup R`: R x (rebuild the holders, write it EXACTLY once).
Read `duty` beside every such rate -- the rebuild half is untimed but it is
most of the wall clock.

Usage
-----
    python3 python/experiments/wr_saturation/run_wr_saturation.py --dry-run
    sudo python3 .../run_wr_saturation.py --batches smoke --out log/wr_saturation/<ts>
    sudo python3 .../run_wr_saturation.py --out log/wr_saturation/<ts>
"""

import argparse
import json
import os
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "python", "lib"))
from prefetch_msr import PrefetchBracket          # noqa: E402

BIN = os.path.join(REPO, "bin", "bw_run")
DEFAULT_BDF = "0000:bd:00.1"
MiB = 1024 * 1024

# --- the core map: identical to run_path1_c2c.py, on purpose ---------------
ISSUER_CPUS = list(range(48, 64))            # socket 1, 16 physical cores
HOLDERS = {"IntraC": list(range(32, 48)), "InterC": list(range(0, 16)),
           "IntraD": list(range(32, 48)), "InterD": list(range(0, 16))}
HOME = {"IntraC": 1, "InterC": 0, "IntraD": 1, "InterD": 0}
CONDUCTOR_CPU = 31                           # socket 0, neither issuer nor holder

STRIPE = 1 * MiB                             # per holder core, contiguous
SHARD_WINDOW = 2 * MiB                       # see the ds gate G_PLACE
ROUNDS = 50
WARMUP_MS = 1000
COLD_WS = 512 * MiB
COLD_DURATION_MS = 2000
DRAM_THREADS = [1, 2, 4, 8, 16, 24]
COREM_THREADS = [1, 2, 4, 8, 16]
DEV_RUNGS = [796, 0]                         # 0 = unpaced
REPS = 3
CELL_TIMEOUT_S = 420
WAIT_POLL_S = 20
QUIET_POLLS = 3

ALL_BATCHES = ["smoke", "host_dram", "host_corem", "host_shard",
               "dev_corem", "dev_shard",
               # ds rev 2 (§10): the allocating write, its own batches so the
               # rev 1 cells are never re-run.
               "smoke_owned", "dev_owned", "dev_owned_shard"]


def holder_setup(series, kind="split", cpus=None):
    if cpus is None:
        cpus = HOLDERS[series]
    name = {"split": "host_dirty_split", "shard": "host_dirty_shard"}[kind]
    return "%s:%d:%s" % (name, len(cpus), ",".join(str(c) for c in cpus))


def core_set(series):
    """0xd2 counts only on-package loads, so the far row needs the remote set."""
    return "xsnp" if series.startswith("Intra") else "remote"


def build_cells(batches):
    cells = []

    def host_dram(series, kernel, n):
        return {"batch": "host_dram", "row": "host_dram", "series": series,
                "actor": "host", "kernel": kernel, "threads": n,
                "case": "WRSAT.host_dram.%s.%s.t%d" % (series, kernel, n)}

    def host_corem(batch, series, n, place="split"):
        return {"batch": batch, "row": "host_corem", "series": series,
                "actor": "host", "kernel": "rfo", "threads": n,
                "place": place,
                "case": "WRSAT.%s.%s.%s.t%d" % (batch, series, place, n)}

    def dev_corem(batch, series, hint, rung, place="split"):
        return {"batch": batch, "row": "dev_corem", "series": series,
                "actor": "device", "hint": hint, "rung": rung, "place": place,
                "case": "WRSAT.%s.%s.%s.%s.r%d" % (batch, series, place, hint,
                                                   int(rung))}

    if "smoke" in batches:
        # The dangerous cell, both hints, plus the host twin as the control.
        cells.append(dev_corem("smoke", "IntraD", "nc_push", 796))
        cells.append(dev_corem("smoke", "IntraD", "nc", 796))
        cells.append(host_corem("smoke", "IntraC", 16))
    if "host_dram" in batches:
        for series in ("IntraC", "InterC"):
            for kernel in ("nt", "rfo"):
                for n in DRAM_THREADS:
                    cells.append(host_dram(series, kernel, n))
    if "host_corem" in batches:
        for series in ("IntraC", "InterC"):
            for n in COREM_THREADS:
                cells.append(host_corem("host_corem", series, n))
    if "host_shard" in batches:
        for series in ("IntraC", "InterC"):
            cells.append(host_corem("host_shard", series, 16, place="shard"))
    if "dev_corem" in batches:
        for series in ("IntraD", "InterD"):
            for hint in ("nc_push", "nc"):
                for r in DEV_RUNGS:
                    cells.append(dev_corem("dev_corem", series, hint, r))
    if "dev_shard" in batches:
        for series in ("IntraD", "InterD"):
            for hint in ("nc_push", "nc"):
                cells.append(dev_corem("dev_shard", series, hint, 0,
                                       place="shard"))
    # ---- ds rev 2 (§10): the THIRD device write opcode, `owned` = -----------
    # RdOwnNoData.  It is the only one of the three that ALLOCATES: the line
    # stays Modified in the DCOH host cache when the cell ends, which is why
    # main() refuses to launch these without bw_run's post-run host flush.
    # Own batches, so nothing from rev 1 is re-run.
    if "smoke_owned" in batches:
        cells.append(dev_corem("smoke_owned", "IntraD", "owned", 0))
    if "dev_owned" in batches:
        for series in ("IntraD", "InterD"):
            for r in DEV_RUNGS:
                cells.append(dev_corem("dev_owned", series, "owned", r))
    if "dev_owned_shard" in batches:
        for series in ("IntraD", "InterD"):
            cells.append(dev_corem("dev_owned_shard", series, "owned", 0,
                                   place="shard"))
    return cells


def cell_argv(cell, csv_path, bdf):
    series = cell["series"]
    argv = [BIN, "--bdf", bdf, "--dir", "wr", "--target", "dram:%d" % HOME[series],
            "--hp", "2M", "--imc", "--case", cell["case"], "--csv", csv_path]

    if cell["row"] == "host_dram":
        argv += ["--actor", "host", "--op-socket", "1",
                 "--ws-bytes", str(COLD_WS), "--threads", str(cell["threads"]),
                 "--setup", "none", "--cold-pass",
                 "--duration-ms", str(COLD_DURATION_MS),
                 "--conductor-cpu", str(CONDUCTOR_CPU)]
        if cell["kernel"] == "nt":
            argv += ["--nt"]
        return argv

    place = cell.get("place", "split")
    holders = HOLDERS[series]
    win = SHARD_WINDOW if place == "shard" else STRIPE * len(holders)
    argv += ["--ws-bytes", str(win), "--window-bytes", str(win),
             "--setup", holder_setup(series, place),
             "--repeat-with-setup", str(ROUNDS),
             "--repeat-warmup-ms", str(WARMUP_MS)]

    if cell["actor"] == "host":
        n = cell["threads"]
        argv += ["--actor", "host", "--op-socket", "1",
                 "--cpus", ",".join(str(c) for c in ISSUER_CPUS[:n]),
                 "--threads", str(n),
                 "--conductor-cpu", str(CONDUCTOR_CPU),
                 "--core-pmon", "--core-set", core_set(series)]
    else:
        argv += ["--actor", "device", "--hint", cell["hint"], "--ports", "2"]
        if cell["rung"]:
            argv += ["--rate-mops", str(cell["rung"])]
    return argv


# --- the shared-hardware gate (same shape as run_path1_c2c.py) -------------
def live_probes():
    try:
        out = subprocess.run(["ps", "-eo", "pid,args"], capture_output=True,
                             text=True, timeout=20).stdout
    except Exception:
        return []
    me = str(os.getpid())
    hits = []
    for line in out.splitlines()[1:]:
        if not any(k in line for k in ("bw_run", "_probe", "coh_runner",
                                       "tgen_test", "run_path")):
            continue
        if "run_wr_saturation" in line or "grep" in line or \
           line.strip().startswith(me):
            continue
        hits.append(line.strip())
    return hits


def wait_for_free(max_wait_s):
    t0, quiet, announced = time.time(), 0, False
    while True:
        hits = live_probes()
        if not hits:
            quiet += 1
            if quiet >= QUIET_POLLS:
                return
        else:
            quiet = 0
            if not announced:
                print("[gate] another experiment is live; waiting")
                announced = True
        if time.time() - t0 > max_wait_s:
            raise SystemExit("REFUSED: still busy after %.0f min"
                             % (max_wait_s / 60.0))
        time.sleep(WAIT_POLL_S)


def ensure_free(max_wait_s):
    if live_probes():
        wait_for_free(max_wait_s)


def git_sha():
    try:
        return subprocess.run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
                              capture_output=True, text=True).stdout.strip()
    except Exception:
        return "unknown"


def bmc_sel_tail(n=5):
    try:
        out = subprocess.run(["ipmitool", "sel", "list"], capture_output=True,
                             text=True, timeout=60).stdout.strip().splitlines()
        return out[-n:]
    except Exception as e:
        return ["<ipmitool unavailable: %s>" % e]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=None)
    ap.add_argument("--batches", default=",".join(ALL_BATCHES))
    ap.add_argument("--reps", type=int, default=REPS)
    ap.add_argument("--bdf", default=DEFAULT_BDF)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--max-wait-min", type=float, default=60.0)
    a = ap.parse_args()

    batches = [b for b in a.batches.split(",") if b]
    for b in batches:
        if b not in ALL_BATCHES:
            raise SystemExit("unknown batch %s (have %s)" % (b, ALL_BATCHES))
    cells = build_cells(batches)
    # ds rev 2 danger 1: an owned write leaves the DCOH holding M, and only a
    # bw_run carrying the post-run host-cache flush may drive it.  Checked on
    # the BINARY, not on the source: a stale bin/ is exactly the case this
    # gate exists for.
    if any(c.get("hint") == "owned" for c in cells):
        with open(os.path.join(REPO, "bin", "bw_run"), "rb") as fh:
            blob = fh.read()
        if b"host_flush_post" not in blob:
            raise SystemExit("bin/bw_run lacks the post-run DCOH host-cache "
                             "flush (host_flush_post); rebuild after Task B1 "
                             "before running an owned cell")
    print("[plan] %d cells x %d reps = %d bw_run invocations"
          % (len(cells), a.reps, len(cells) * a.reps))
    if a.dry_run:
        for c in cells[:8]:
            print("   ", " ".join(cell_argv(c, "/dev/null", a.bdf)))
        print("    ... (%d more)" % max(0, len(cells) - 8))
        return 0

    out = a.out or os.path.join(REPO, "log", "wr_saturation",
                                time.strftime("%Y%m%d_%H%M"))
    out = os.path.abspath(out)
    os.makedirs(out, exist_ok=True)

    pf = PrefetchBracket()
    as_found = pf.read_all()
    sel_before = bmc_sel_tail()
    manifest = {
        "experiment": "wr_saturation",
        "ds": "doc/specs/2026-09-02-wr-saturation-ds.zh.md",
        "git_sha": git_sha(),
        "started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "argv": sys.argv,
        "batches": batches,
        "reps": a.reps,
        "msr_1a4_before_run": pf.summary(),
        "msr_1a4_per_cpu_unique": sorted(set(as_found.values())),
        "bmc_sel_before": sel_before,
        "cells": [c["case"] for c in cells],
    }
    ensure_free(a.max_wait_min * 60.0)
    pf.arm()
    pf.dirty = True
    rc_all = 0
    try:
        for rep in range(1, a.reps + 1):
            for cell in cells:
                d = os.path.join(out, cell["batch"], "p%d" % rep)
                os.makedirs(os.path.join(d, "raw"), exist_ok=True)
                csv_path = os.path.join(d, "bw.csv")
                argv = cell_argv(cell, csv_path, a.bdf)
                log = os.path.join(d, "raw", cell["case"] + ".log")
                ensure_free(a.max_wait_min * 60.0)
                t0 = time.time()
                with open(log, "w") as fh:
                    fh.write(" ".join(argv) + "\n\n")
                    fh.flush()
                    try:
                        p = subprocess.run(argv, stdout=fh, stderr=subprocess.STDOUT,
                                           timeout=CELL_TIMEOUT_S)
                        rc = p.returncode
                    except subprocess.TimeoutExpired:
                        rc = 124
                        fh.write("\nTIMEOUT after %d s\n" % CELL_TIMEOUT_S)
                if rc:
                    rc_all = rc
                print("[rep%d] %-52s rc=%d  %5.1f s" %
                      (rep, cell["case"], rc, time.time() - t0))
                sys.stdout.flush()
    finally:
        pf.restore()
        bad = pf.verify()
        manifest["msr_1a4_restore_bad"] = bad
        manifest["bmc_sel_after"] = bmc_sel_tail()
        manifest["finished_utc"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        manifest["worst_rc"] = rc_all
        with open(os.path.join(out, "manifest.json"), "w") as fh:
            json.dump(manifest, fh, indent=2)
        print("[msr] restored; mismatched cpus: %d" % len(bad))
        print("[bmc] SEL tail after the run:")
        for l in manifest["bmc_sel_after"]:
            print("      %s" % l)
        print("[out] %s" % out)
    return rc_all


if __name__ == "__main__":
    sys.exit(main())
