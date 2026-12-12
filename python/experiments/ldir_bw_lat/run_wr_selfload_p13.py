#!/usr/bin/env python3
"""
E8a -- the P1 / P3 host WRITE self-load ladder.

WHAT THIS IS.  `ldir_bw_lat` measured what a host core pays to READ a line that
lives in another core's L2, as a function of how much of that same forwarding
the rest of the socket is already doing.  This runs the WRITE twin: the probe
stores to a line another core holds M (an RFO that has to take the line away
from it) while sixteen pair consumers do exactly that same thing to their own
holders.  Nine rungs, two rows, three reps.

    work order  doc/specs/2026-09-02-understanding-round2-experiments-work-order.zh.md  E8a
    ds          doc/specs/done/2026-08-21-ldir-bwlat-ds.zh.md  section 12
    results     doc/opened_issues/wr_selfload/README.md
    twin        E8b, python/experiments/host_bw_lat/run_wr_ladder.py (P2 / P4)

THE RUNGS ARE THIS INSTRUMENT'S OWN CEILING, and E6's number is only the gate
-- see the CEILING comment below for why the first run got that wrong and what
it cost.

WHAT THE WRITE RUN GIVES UP.  G1, the forward witness, is load-retirement only
(0xd2 / 0xd3) and a store retires without any of it, so `--probe-op write`
switches the core counters to `--vcore-set rfo` and the manifest says
`g1_judged=false`.  ds section 12.3 has the encodings and which half of them is
verified rather than inferred.  Read section 12.7 before quoting any number
from this run.
"""
import argparse
import json
import os
import subprocess
import sys
import time

BIN = "bin/home_interf_probe"
RIGLOCK = "log/gdir_bw_lat/.rig.lock"

# THE LADDER IS SPACED ON THIS INSTRUMENT'S OWN CEILING, not on E6's.
#
# E6 measured the same KIND of stream -- 16 issuers RFO-ing 16 holder cores' M
# lines -- with `bw_run` and a `host_dirty_split:16` placement, and got 59.03
# GiB/s near and 41.21 far (`doc/opened_issues/wr_saturation/README.md`
# section 2).  This probe's pair pool is a different generator: 16 holder /
# consumer PAIRS with double-buffered 256 KiB buffers and a wave pacer, and
# the first E8a run (log/wr_selfload/p13_host_20260902_213716_*) measured its
# unpaced rate at 74.35 GiB/s near and 36.43 far -- 1.26x E6's figure on the
# near path and 0.88x on the far one.  Spacing the near rungs on 59.03
# therefore stopped the paced ladder at 51.65 and left a 23 GiB/s hole between
# the top paced rung and the unpaced one.
#
# The far path is the interesting half: this pool reaches only 88 % of what
# bw_run's 16-thread `host_dirty_split` reaches across the socket, so the E6
# gate (0.90) FAILS there by design, not by accident.  The reducer reports the
# fraction rather than hiding it.
#
# `wr_selfload/README.md` blind spot 3 already states the rule this follows:
# the x axis of the figure is the achieved bandwidth OF THIS INSTRUMENT, so
# that is what the rungs must be spaced on.  E6's number stays as the GATE
# reference (`--press-frac-e6`), which is a different question: "is this pool
# generating the same kind of traffic at a comparable rate".
CEILING = {"ldir_intraC": 74.35, "ldir_interC": 36.43}
E6_CEILING = {"ldir_intraC": 59.03, "ldir_interC": 41.21}
PATHNAME = {"ldir_intraC": "P1 (S1 core writes an S1 core's M line)",
            "ldir_interC": "P3 (S1 core writes an S0 core's M line)"}


def ladder(row):
    c = CEILING[row]
    return ["0"] + ["%g" % round(c * k / 8.0, 2) for k in range(1, 8)] + ["unpaced"]


def rig_busy():
    try:
        out = subprocess.run(["ps", "-eo", "comm="], capture_output=True,
                             text=True, timeout=20).stdout
    except Exception:
        return ["ps failed"]
    hits = []
    for line in out.splitlines():
        c = line.strip()
        if c in ("bw_run", "coh_runner", "tgen_test", "walker_probe") or \
           (c.endswith("_probe") and "home_interf" not in c):
            hits.append(c)
        elif c == "home_interf_pro":
            hits.append(c)
    return hits


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rows", default="ldir_intraC,ldir_interC")
    ap.add_argument("--probe-op", default="write", choices=["write", "read"])
    ap.add_argument("--press-op", default="wr", choices=["wr", "rd"])
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--stamp", default=time.strftime("%Y%m%d_%H%M%S"))
    ap.add_argument("--sample-window-s", default="2.0")
    ap.add_argument("--warmup-s", default="1.0")
    ap.add_argument("--solo-s", default="1.0")
    ap.add_argument("--recovery-s", default="1.0")
    ap.add_argument("--out-root", default="log/wr_selfload")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    rows = [r for r in a.rows.split(",") if r]
    for r in rows:
        if r not in CEILING:
            sys.exit("unknown row %r (ldir_intraC|ldir_interC)" % r)

    cells = []
    for row in rows:
        out = "%s/p13_host_%s_%s" % (a.out_root, a.stamp, row)
        argv = [BIN, "--row", row, "--out-dir", out,
                "--press-mode", "unrel",
                "--press-op", a.press_op,
                "--probe-op", a.probe_op,
                "--holder-mode", "redirty",
                "--victim-targets", " ".join(ladder(row)),
                "--reps", str(a.reps),
                "--solo-s", a.solo_s,
                "--warmup-s", a.warmup_s,
                "--sample-window-s", a.sample_window_s,
                "--recovery-s", a.recovery_s]
        if a.probe_op == "write":
            argv += ["--hops", "1", "--vcore-set", "rfo"]
        cells.append((row, out, argv))

    for row in rows:
        print("[plan] %-42s ladder ceiling %.2f GiB/s (E6 %.2f)  rungs: %s"
              % (PATHNAME[row], CEILING[row], E6_CEILING[row],
                 " ".join(ladder(row))))
    print("[plan] %d rows x 9 rungs x %d reps = %d cells"
          % (len(cells), a.reps, len(cells) * 9 * a.reps))
    if a.dry_run:
        for _, _, argv in cells:
            print("  " + " ".join(argv))
        return 0

    busy = rig_busy()
    if busy:
        sys.exit("REFUSED: the rig is busy: %s" % ", ".join(sorted(set(busy))))

    manifest = {"stamp": a.stamp, "rows": rows, "probe_op": a.probe_op,
                "press_op": a.press_op, "reps": a.reps,
                "ladder_ceiling_gib_s": CEILING,
                "e6_ceiling_gib_s": E6_CEILING,
                "ladder": {r: ladder(r) for r in rows}, "cells": []}
    rc_worst = 0
    t0 = time.time()
    for i, (row, out, argv) in enumerate(cells):
        print("\n[%d/%d] %s -> %s" % (i + 1, len(cells), row, out), flush=True)
        t = time.time()
        rc = subprocess.call(argv)
        dt = time.time() - t
        print("      rc=%d  %.1f s" % (rc, dt), flush=True)
        manifest["cells"].append({"row": row, "out": out, "argv": argv,
                                  "rc": rc, "elapsed_s": dt})
        rc_worst = max(rc_worst, rc)
    manifest["elapsed_s"] = time.time() - t0
    manifest["rc_worst"] = rc_worst

    mdir = "%s/p13_host_%s_runner" % (a.out_root, a.stamp)
    os.makedirs(mdir, exist_ok=True)
    with open(os.path.join(mdir, "runner.json"), "w") as f:
        json.dump(manifest, f, indent=2)
    print("\n[done] worst rc = %d, %.1f s, runner manifest in %s"
          % (rc_worst, manifest["elapsed_s"], mdir))
    return rc_worst


if __name__ == "__main__":
    sys.exit(main())
