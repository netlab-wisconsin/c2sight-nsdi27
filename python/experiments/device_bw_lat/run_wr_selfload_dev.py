#!/usr/bin/env python3
"""
E8c -- the four paths' DEVICE write self-load ladders (`Dev W` x 4).

    work order  doc/specs/2026-09-02-understanding-round2-experiments-work-order.zh.md  E8c
    ds          doc/specs/done/2026-08-17-device-bw-lat-ds.zh.md  section 8
    results     doc/opened_issues/wr_selfload/README.md  section 5, the four Dev W rows
    prereq      E5-p0 (go): doc/opened_issues/cha_imc_bottleneck/README.md

WHAT THE DEVICE WRITE STREAM CAN AND CANNOT BE.  Three shapes were considered
and two are ruled out by measurement, not by taste:

  TGEN_MODE_PRESSURE   the hardware wraps by itself -- UNAVAILABLE.
                       tgen_pressure_launch_bad() refuses cache_hint[4], i.e.
                       every TGEN_HINT_WR_*, and the host mirror refuses it
                       first.
  walker ISSUE         wraps inside a solved family -- TOO SLOW.  E5-p0
                       measured the walker at 24.0 Mops/s writing, 6 % of this
                       device's 398 Mops/s WOWrInvF ceiling, so it cannot
                       reach any rung.
  plain ISSUE          what this uses.  A plain task does NOT wrap (its
                       addresses are address + i*stride), so `times` is sized
                       to the arena, one launch covers the arena once, and the
                       probe's sampling loop already ends the cell when port 0
                       goes quiet -- which is exactly when that pass finishes.

THE LATENCY FRAME CHANGED.  A write task fires no AR, so port 1's window
counter moves from P1_AR_FIRE to P1_AW_FIRE and the victim latency is
delta BAT_CYCLES / delta AW_FIRE in PLD cycles.  There is no barrier and so no
factor of two: port 1 is TGEN_MODE_SERIALIZE, one outstanding request ever, so
the request IS the completion boundary.  What it completes AT is the B
response reaching the generator, not the data reaching DRAM -- read ds section
8.6 blind spot 1 before putting this on the same axis as the host write bars.

RATE LADDER.  Nine rungs at k/8 of each (path, hint) ceiling measured by
doc/opened_issues/device_bw_ceiling/README.md, plus unpaced.  ItoMWr is the
only op that cares which socket the memory is on (730 near, 595 far).
"""
import argparse
import json
import os
import subprocess
import sys
import time

BIN = "bin/device_bw_lat_probe"

# device_bw_ceiling/README.md, unpaced, median of 3, 1 GiB window.
# (row, hint) -> Mops/s ceiling.
CEIL = {
    ("d__s1dram",   "wr_nc"):      398.0,   # WOWrInvF, capped inside the IP
    ("d__s1dram",   "wr_nc_push"): 730.0,   # ItoMWr, near home
    ("d__s0dram",   "wr_nc"):      398.0,   # WOWrInvF does not care about the socket
    ("d__s0dram",   "wr_nc_push"): 595.0,   # ItoMWr loses 18.5 % across the socket
    ("d1_interD",   "wr_nc"):      395.0,   # wr_saturation section 3, shard placement
    ("d1_interD",   "wr_nc_push"): 724.0,
    ("d1_interCD",  "wr_nc"):      395.0,
    ("d1_interCD",  "wr_nc_push"): 715.0,
}
PATHNAME = {
    "d__s1dram":  "P2 (device writes near host DRAM)",
    "d__s0dram":  "P4 (device writes far host DRAM)",
    "d1_interD":  "P1 (device writes a near core's M line)",
    "d1_interCD": "P3 (device writes a far core's M line)",
}
ROWS = ["d__s1dram", "d__s0dram", "d1_interD", "d1_interCD"]
HINTS = ["wr_nc", "wr_nc_push"]


def ladder(row, hint):
    c = CEIL[(row, hint)]
    return ",".join(["%g" % round(c * k / 8.0, 1) for k in range(1, 8)] + ["0"])
    # NOTE: in this probe `--rates` is per-engine Mops/s and the literal 0 means
    # UNPACED, not parked; the no-antagonist anchor is the separate token `off`.


def rig_busy():
    try:
        out = subprocess.run(["ps", "-eo", "comm="], capture_output=True,
                             text=True, timeout=20).stdout
    except Exception:
        return ["ps failed"]
    names = {"bw_run", "coh_runner", "tgen_test", "walker_probe",
             "host_bw_lat_pro", "home_interf_pro"}
    return [c.strip() for c in out.splitlines() if c.strip() in names]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rows", default=",".join(ROWS))
    ap.add_argument("--hints", default=",".join(HINTS))
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--stamp", default=time.strftime("%Y%m%d_%H%M%S"))
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--out-root", default="log/wr_selfload")
    ap.add_argument("--smoke", action="store_true",
                    help="one row, one hint, one rep, three rungs -- the "
                         "first-contact cell the ds asks for before the "
                         "campaign (BMC SEL is checked either side by hand)")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    rows = [r for r in a.rows.split(",") if r]
    hints = [h for h in a.hints.split(",") if h]
    if a.smoke:
        rows, hints, a.reps = ["d__s1dram"], ["wr_nc"], 1
    for r in rows:
        if r not in PATHNAME:
            sys.exit("unknown row %r" % r)
    for h in hints:
        if h not in HINTS:
            sys.exit("unknown hint %r (wr_nc|wr_nc_push)" % h)

    cells = []
    for row in rows:
        for hint in hints:
            rates = "200,398,0" if a.smoke else ladder(row, hint)
            out = "%s/dev_%s_%s_%s" % (a.out_root, a.stamp, row, hint)
            argv = [BIN, "--bdf", a.bdf, "--row", row,
                    "--hint", hint, "--victim-hint", hint,
                    "--rates", rates,
                    "--reps", str(a.reps),
                    "--out-dir", out]
            cells.append((row, hint, out, argv))

    for row, hint, out, _ in cells:
        print("[plan] %-38s %-11s ceiling %6.1f Mops/s"
              % (PATHNAME[row], hint, CEIL[(row, hint)]))
    print("[plan] %d runs x %d reps%s" % (len(cells), a.reps,
                                          "  (SMOKE)" if a.smoke else ""))
    if a.dry_run:
        for _, _, _, argv in cells:
            print("  " + " ".join(argv))
        return 0

    busy = rig_busy()
    if busy:
        sys.exit("REFUSED: the rig is busy: %s" % ", ".join(sorted(set(busy))))

    manifest = {"stamp": a.stamp, "rows": rows, "hints": hints,
                "reps": a.reps, "smoke": a.smoke, "ceiling_mops": {
                    "%s/%s" % k: v for k, v in CEIL.items()},
                "cells": []}
    rc_worst = 0
    t0 = time.time()
    for i, (row, hint, out, argv) in enumerate(cells):
        print("\n[%d/%d] %s %s -> %s" % (i + 1, len(cells), row, hint, out), flush=True)
        t = time.time()
        rc = subprocess.call(argv)
        dt = time.time() - t
        print("      rc=%d  %.1f s" % (rc, dt), flush=True)
        manifest["cells"].append({"row": row, "hint": hint, "out": out,
                                  "argv": argv, "rc": rc, "elapsed_s": dt})
        rc_worst = max(rc_worst, rc)
    manifest["elapsed_s"] = time.time() - t0
    manifest["rc_worst"] = rc_worst

    mdir = "%s/dev_%s_runner" % (a.out_root, a.stamp)
    os.makedirs(mdir, exist_ok=True)
    with open(os.path.join(mdir, "runner.json"), "w") as f:
        json.dump(manifest, f, indent=2)
    print("\n[done] worst rc = %d, %.1f s" % (rc_worst, manifest["elapsed_s"]))
    return rc_worst


if __name__ == "__main__":
    sys.exit(main())
