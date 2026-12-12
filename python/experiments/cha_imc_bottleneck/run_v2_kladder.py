#!/usr/bin/env python3
"""
E5 tier 0 -- the k-ladder: where is the CONTROLLER's ceiling, and is the
14 GB/s spread figure a controller limit or a requester one?

    work order  doc/specs/2026-09-02-understanding-rev-experiments-work-order.zh.md  E5
    results     doc/opened_issues/cha_imc_bottleneck/README.md
    v1 run      log/cha_imc_bottleneck/formal_20260828_001542/

WHAT v1 ALREADY SETTLED, so this does not re-measure it.  v1 read
ceiling_gbps_SS = 4.01 GB/s (one CHA, one controller) and
ceiling_gbps_DS = 14.18 (fifteen CHAs, the SAME controller).  A controller
that passes 14.18 is not the thing capping one CHA at 4.01, so **"the cap is
per controller" is already refuted** and this campaign does not spend a cell
on it.

WHAT IS LEFT is a two-way choice -- per CHA, or per (CHA, controller) -- and
the k-ladder does NOT discriminate it (varying k varies CHAs, not
controllers-per-CHA).  That is tier 1's `SB` arm.  What the k-ladder is for is
the OTHER half of E5's question: locating the controller's own ceiling, and
removing a confound in v1's spread arm.

THE `local` ROW IS NOT OPTIONAL.  On v1's `remote` geometry the spread arm is
pinned near 14.1 GB/s by 16 socket-1 cores crossing UPI -- DS 14.18 and DD
14.10 land on *different* controllers and still agree, which is the signature
of a requester-side limit, not a controller one.  Since 4 x 4.0 = 16 > 14.1,
the remote ladder saturates on the requester by k = 4 and says nothing about
the controller.  A local controller reads 30.2 GB/s
(`doc/opened_issues/dram_rw_bwlat/README.md`), which leaves room to k ~ 8.

READ THE ANSWER OFF `ceiling_gbps_*` IN EACH RUN'S manifest.json:
  ceiling(k) rises with k and then flattens -> the flat value is the
      CONTROLLER ceiling and the slope is the per-CHA cap.
  ceiling(k) flat from k = 1 -> the cap is per controller after all, and v1's
      DS number needs re-examining.

HUGEPAGE CONSTRAINT: node 0 has two free 1 GiB pages, so --arena-mib 2048
--pool-page 1G.  If GD_G_NO_REUSE (0x0100) fires at local rates -- the SS
bucket is 29 MiB and a 32 GB/s stream eats it in about a millisecond -- drop
to --pool-page 2M --arena-mib 4096 and re-run that invocation.
"""
import argparse
import json
import os
import subprocess
import sys
import time

BIN = "bin/cha_imc_bottleneck_probe"

# v1's geometry, and its local twin.  Both keep --home-node 0: the pools are
# always node-0 backed, and what changes is which socket issues.
GEOM = {
    "remote": dict(req_sock=1, probe_cpu=36, press_cpus="37-52", class_cpu=4),
    "local":  dict(req_sock=0, probe_cpu=21, press_cpus="5-20",  class_cpu=4),
}
KS = [1, 2, 4, 8, 15]


def rig_busy():
    try:
        out = subprocess.run(["ps", "-eo", "comm="], capture_output=True,
                             text=True, timeout=20).stdout
    except Exception:
        return ["ps failed"]
    names = {"bw_run", "coh_runner", "tgen_test", "walker_probe",
             "host_bw_lat_pro", "home_interf_pro", "device_bw_lat_p",
             "cha_imc_bottle"}
    return [c.strip() for c in out.splitlines() if c.strip() in names]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--geom", default="remote,local")
    ap.add_argument("--ks", default=",".join(str(k) for k in KS))
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--cha-x", type=int, default=15)
    ap.add_argument("--stamp", default=time.strftime("%Y%m%d_%H%M%S"))
    ap.add_argument("--arena-mib", default="2048")
    ap.add_argument("--pool-page", default="1G")
    ap.add_argument("--retries", type=int, default=4,
                    help="re-attempts per invocation when the pool build fails "
                         "GD_G_IMC_MODEL (0x0002).  That gate is the per-window "
                         "seed/shadow hammer in gd_pool.c:455-481, and it is "
                         "FLAKY, not a function of the flags: measured "
                         "2026-09-03, the same --max-y 1 gave 'no window "
                         "survived' and a clean 1/2 on consecutive runs, while "
                         "--max-y 2 gave 0/2 twice and then 2/2.  Only two 1 GiB "
                         "pages exist on node 0, so there are only two windows "
                         "to draw from and one bad hammer loses the run.  "
                         "Retrying is the right answer; loosening the gate is "
                         "not.")
    ap.add_argument("--out-root", default="log/cha_imc_bottleneck")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    geoms = [g for g in a.geom.split(",") if g]
    ks = [int(k) for k in a.ks.split(",") if k]
    for g in geoms:
        if g not in GEOM:
            sys.exit("unknown --geom %r (remote|local)" % g)

    cells = []
    for g in geoms:
        G = GEOM[g]
        common = ["--home-node", "0",
                  "--req-sock", str(G["req_sock"]),
                  "--probe-cpu", str(G["probe_cpu"]),
                  "--press-cpus", G["press_cpus"],
                  "--class-cpu", str(G["class_cpu"]),
                  "--cha-x", str(a.cha_x),
                  "--arena-mib", a.arena_mib,
                  "--pool-page", a.pool_page,
                  "--rungs", "unpaced",
                  "--reps", str(a.reps),
                  "--pass", "base"]
        # k = 0 reference: the single-CHA arms, which need no companion set.
        out = "%s/v2k_%s_%s_ref" % (a.out_root, a.stamp, g)
        cells.append((g, 0, out,
                      [BIN, "--out-dir", out, "--rows", "SS,SD"] + common))
        # Each k needs its own invocation: changing the companion set rebuilds
        # the pool, so k cannot share one.
        for k in ks:
            out = "%s/v2k_%s_%s_k%d" % (a.out_root, a.stamp, g, k)
            cells.append((g, k, out,
                          [BIN, "--out-dir", out, "--rows", "DS,DD",
                           "--max-y", str(k)] + common))

    for g, k, out, _ in cells:
        print("[plan] %-7s k=%-3s -> %s" % (g, k if k else "ref", out))
    print("[plan] %d invocations x %d reps" % (len(cells), a.reps))
    if a.dry_run:
        for _, _, _, argv in cells:
            print("  " + " ".join(argv))
        return 0

    busy = rig_busy()
    if busy:
        sys.exit("REFUSED: the rig is busy: %s" % ", ".join(sorted(set(busy))))

    man = {"stamp": a.stamp, "geom": geoms, "ks": ks, "reps": a.reps,
           "cha_x": a.cha_x, "cells": []}
    worst = 0
    t0 = time.time()
    for i, (g, k, out, argv) in enumerate(cells):
        print("\n[%d/%d] %s k=%s" % (i + 1, len(cells), g, k if k else "ref"),
              flush=True)
        t = time.time()
        rc, tries = 1, 0
        while tries <= a.retries:
            tries += 1
            rc = subprocess.call(argv)
            if rc == 0:
                break
            if tries <= a.retries:
                print("      pool build lost its windows; retry %d/%d"
                      % (tries, a.retries), flush=True)
        dt = time.time() - t
        print("      rc=%d  %.1f s  (%d attempt%s)"
              % (rc, dt, tries, "" if tries == 1 else "s"), flush=True)
        man["cells"].append({"geom": g, "k": k, "out": out, "argv": argv,
                             "rc": rc, "attempts": tries, "elapsed_s": dt})
        worst = max(worst, rc)
    man["elapsed_s"] = time.time() - t0
    man["rc_worst"] = worst
    mdir = "%s/v2k_%s_runner" % (a.out_root, a.stamp)
    os.makedirs(mdir, exist_ok=True)
    json.dump(man, open(os.path.join(mdir, "runner.json"), "w"), indent=2)
    print("\n[done] worst rc = %d, %.1f s" % (worst, man["elapsed_s"]))
    return worst


if __name__ == "__main__":
    sys.exit(main())
