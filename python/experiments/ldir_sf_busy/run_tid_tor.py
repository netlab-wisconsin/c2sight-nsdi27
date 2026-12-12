#!/usr/bin/env python3
"""
E9 -- the sfb figures' TOR-residency dashed line, over the FULL ladder.

WHAT THIS FIXES.  `doc/writing/plots/mod_sf/bwlat/sfb_preview_points.csv` has a
`chaX_occ_per_ins` column, and it is a CLASS AVERAGE over everything that
entered CHA X -- at the top rung CHA X takes 402 M requests/s and the probe is
1.6 % of them, so the column reads -2.6 ns and points the wrong way.  The
number the figure actually wants is the PROBE's OWN TOR window: pass 6,
`BW_PMON_SFB_OWN_TOR`, whose FILTER0 is the probe core's tid.  That has only
ever been run at three rungs (0 / 5 / 20 GiB/s,
`log/ldir_sf_busy/census_B_20260825_1918/B3/`), where the `same` arm's lookup
top rung went 67.4 -> 151.6 ns and explained 84 of the solid line's +92.

    work order  doc/specs/2026-09-02-understanding-round2-experiments-work-order.zh.md  E9
    figure      F14, doc/writing/plots/mod_sf/bwlat/  (the FIGURE session freezes it)
    results     doc/opened_issues/ldir_sf_busy/README.md

THE ROWS THIS CAN AND CANNOT DO.

  sfb_intraC   P1, HOST probe   -- pass 6 works.  This is the row that carries
                                   the headline claim.
  sfb_interC   P3, HOST probe   -- pass 6 is accepted, but the probe is a core
                                   of socket 0 and CHA X is on socket 1, so a
                                   cross-socket request reaches the home on RRQ
                                   while pass 6's slots are IA/IRQ.  Expect the
                                   probe to read as ABSENT at the home hop.
                                   That is not a bug and it is not nothing: a
                                   flat dashed line at zero IS the evidence for
                                   "on P3 the time is somewhere else", which is
                                   what the work order pre-registered.
                                   `--ingress-side req` moves the counted hop
                                   to CHA X' where the probe does arrive on
                                   IRQ; passes 29-34 are refused there.
  sfb_interD_* / sfb_interCD_*   -- DEVICE probe.  Pass 6 and pass 7 are
                                   REFUSED outright (home_interf_probe.c near
                                   :8663): a device request carries no tid, so
                                   a tid filter cannot select it.  These two
                                   figures get no dashed line from this run.
                                   The work order's suggested substitute (a
                                   TOR_XTRA_NOFILT PRQ class) is a NEW pmon
                                   group, not an existing pass -- it is not in
                                   this runner and it is not measured.

THE LADDER IS NOT INVENTED HERE.  It is read off the rungs already in
`doc/writing/plots/mod_sf/bwlat/data/summary_sfb.csv`, so every dashed point
lands on an existing solid point: lookup 0 2 5 10 20 40 60 80 unpaced, alloc
0 0.25 0.5 1 1.5 2 2.5.  Changing them would put the two lines on different x.
"""
import argparse
import json
import os
import subprocess
import sys
import time

BIN = "bin/home_interf_probe"
# The map the census_B B3 template used.  It carries the high table
# (`hidelta 30..37`) that --walk-map needs and that the low-table-only maps
# under log/addr_map/ do not have.  It is boot-INVARIANT: the file is a
# PA-keyed hardware XOR model and its sha is identical across the two most
# recent boots (doc/opened_issues/imc_pa_mapping/README.md, and this boot's
# imc_pa_map_probe re-checked it at G_CHA 96/96).
WALK_MAP = "log/cha_hash_verify/full64_20260822_032209/addr_map.txt"

# The rungs the SOLID line already stands on, read off
# doc/writing/plots/mod_sf/bwlat/data/summary_sfb.csv.  A dashed point that is
# not on a solid point cannot be read against it, so these are copied, never
# chosen.
#
# `sfb_intraC` carries a DENSIFY pass that the other row does not: the pressure
# saturates at about 11.6 GiB/s, so the plain ladder jumps straight from 10 to
# saturation and the solid line's whole climb (90.8 -> 117.5 -> 127.9 -> 135.7
# -> 146.4 ns) happens between two of its rungs.  --densify adds exactly the
# extra rungs that campaign used.
LADDER = {
    "fwd":   "0 2 5 10 20 40 60 80 unpaced",   # `fwd` is what the CSV calls `lookup`
    "alloc": "0 0.25 0.5 1 1.5 2 2.5",
}
DENSIFY = {
    ("sfb_intraC", "fwd"):   "7.5 10.5 11 11.25 11.5",
    ("sfb_intraC", "alloc"): "2.25 2.4 2.55 2.6",
}
HOST_ROWS = ["sfb_intraC", "sfb_interC"]


def rig_busy():
    try:
        out = subprocess.run(["ps", "-eo", "comm="], capture_output=True,
                             text=True, timeout=20).stdout
    except Exception:
        return ["ps failed"]
    names = {"bw_run", "coh_runner", "tgen_test", "walker_probe",
             "host_bw_lat_pro", "home_interf_pro", "device_bw_lat_p"}
    return [c.strip() for c in out.splitlines() if c.strip() in names]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rows", default=",".join(HOST_ROWS))
    ap.add_argument("--sf", default="fwd,alloc")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--stamp", default=time.strftime("%Y%m%d_%H%M%S"))
    ap.add_argument("--walk-map", default=WALK_MAP)
    ap.add_argument("--passes", default="1,6")
    ap.add_argument("--densify", action="store_true",
                    help="run ONLY the extra rungs sfb_intraC's solid line has "
                         "and the plain ladder does not (7.5/10.5/11/11.25/11.5 "
                         "on fwd, 2.25/2.4/2.55/2.6 on alloc).  Kept a separate "
                         "pass so the plain ladder's run dir stays one campaign.")
    ap.add_argument("--ingress-side", default=None, choices=["home", "req"],
                    help="sfb cross-socket rows only: which HOP is counted. "
                         "home (the probe's default) is CHA X, entered over UPI "
                         "through RRQ -- and on sfb_interC that is the WRONG "
                         "socket for a tid filter, so pass 6 aliases onto a "
                         "socket-1 core with the probe's core index and reports "
                         "pressure traffic as if it were the probe.  `req` "
                         "counts at the requester-side slice X', which is on "
                         "the probe's own socket, so the tid can match.  "
                         "Passes 29-34 are refused under `req`.")
    ap.add_argument("--out-root", default="log/ldir_sf_busy")
    ap.add_argument("--no-strict", action="store_true",
                    help="drop --strict.  The G2 5%% cap trips on a single "
                         "transient (a known trap); the RIGHT answer is to "
                         "re-run that rung, not to widen the gate, so this "
                         "exists for triage only and the manifest records it.")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    rows = [r for r in a.rows.split(",") if r]
    sfs = [s for s in a.sf.split(",") if s]
    for r in rows:
        if r not in HOST_ROWS:
            sys.exit("REFUSED: %s is a device probe row -- pass 6 is refused "
                     "there (a device request has no tid).  See the module "
                     "docstring." % r)
    for s in sfs:
        if s not in LADDER:
            sys.exit("unknown --sf %r (fwd|alloc)" % s)
    if not os.path.exists(a.walk_map):
        sys.exit("REFUSED: --walk-map %s does not exist" % a.walk_map)

    cells = []
    for row in rows:
        for sf in sfs:
            rungs = LADDER[sf]
            if a.densify:
                rungs = DENSIFY.get((row, sf))
                if not rungs:
                    print("[skip] %s %s has no densify rungs" % (row, sf))
                    continue
            out = "%s/tid_tor_%s/%s__%s_host" % (a.out_root, a.stamp, row, sf)
            argv = [BIN, "--row", row, "--out-dir", out,
                    "--walk-map", a.walk_map,
                    "--press-sf", sf,
                    "--victim-owner", "host",
                    "--press-site", "home",
                    "--cha-rel", "same,diff",
                    "--pmon-passes", a.passes,
                    "--victim-targets", rungs,
                    "--reps", str(a.reps),
                    "--solo-s", "1.0", "--warmup-s", "1.0",
                    "--sample-window-s", "2.0", "--recovery-s", "1.0"]
            if a.ingress_side:
                argv += ["--ingress-side", a.ingress_side]
            if not a.no_strict:
                argv.append("--strict")
            cells.append((row, sf, out, argv))

    for row, sf, out, argv in cells:
        n = len(argv[argv.index("--victim-targets") + 1].split())
        print("[plan] %-12s %-6s %d rungs x %d reps x 2 cha_rel -> %s"
              % (row, sf, n, a.reps, out))
    print("[plan] %d invocations" % len(cells))
    if a.dry_run:
        for _, _, _, argv in cells:
            print("  " + " ".join(argv))
        return 0

    busy = rig_busy()
    if busy:
        sys.exit("REFUSED: the rig is busy: %s" % ", ".join(sorted(set(busy))))

    manifest = {"stamp": a.stamp, "rows": rows, "sf": sfs, "reps": a.reps,
                "walk_map": a.walk_map, "passes": a.passes,
                "strict": not a.no_strict, "ladder": LADDER, "cells": []}
    rc_worst = 0
    t0 = time.time()
    for i, (row, sf, out, argv) in enumerate(cells):
        # flush: this runner's stdout is redirected to a log file, so an
        # unflushed print leaves the progress markers invisible for the whole
        # run while the child probe's own writes appear immediately.
        print("\n[%d/%d] %s %s -> %s" % (i + 1, len(cells), row, sf, out),
              flush=True)
        t = time.time()
        rc = subprocess.call(argv)
        dt = time.time() - t
        print("      rc=%d  %.1f s" % (rc, dt), flush=True)
        manifest["cells"].append({"row": row, "sf": sf, "out": out,
                                  "argv": argv, "rc": rc, "elapsed_s": dt})
        rc_worst = max(rc_worst, rc)
    manifest["elapsed_s"] = time.time() - t0
    manifest["rc_worst"] = rc_worst

    mdir = "%s/tid_tor_%s" % (a.out_root, a.stamp)
    os.makedirs(mdir, exist_ok=True)
    with open(os.path.join(mdir, "runner.json"), "w") as f:
        json.dump(manifest, f, indent=2)
    print("\n[done] worst rc = %d, %.1f s" % (rc_worst, manifest["elapsed_s"]))
    return rc_worst


if __name__ == "__main__":
    sys.exit(main())
