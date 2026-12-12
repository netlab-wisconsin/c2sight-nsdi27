#!/usr/bin/env python3
"""The P2 / P4 host WRITE self-load LADDER -- both pressure kernels.

WHAT THIS IS.  A ladder of host_bw_lat_probe runs on the two write paths
(P2 = S1 cores -> S1 DRAM, P4 = S1 cores -> S0 DRAM), each run one
`--cha-group` pass over nine rungs: parked, seven eighths of that path's own
achieved ceiling, and unpaced.

    ds (wb, current)  doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md
    ds (wr, history)  doc/specs/done/2026-08-14-host-bw-lat-knee-queue-plan.zh.md s11
    results           doc/opened_issues/wr_selfload/README.md
    reducer           python/experiments/host_bw_lat/reduce_wr_selfload.py

TWO PRESSURE KERNELS, TWO RUN FAMILIES, ONE SCRIPT.

    --pressure-dir wr  -> `wrladder_*`, the 2026-09-02 NT-store pressure.
                          Five groups.  KEPT so the old runs reproduce.
    --pressure-dir wb  -> `wbladder_*`, the 2026-09-03 SELF-LOAD pressure:
                          seed a 64-line sub-batch dirty, MFENCE, flush it
                          back, MFENCE -- the same operation the probe times.
                          Six groups (tor_drd, a READ class, is replaced by
                          tor_clflush and tor_rfo, the write kernel's two).

The two families are NOT interchangeable and must never share an axis: wb's
achieved GiB/s counts flushed lines only, and an equal volume of RFO reads
rides on the media beside them (ds section 10 blind spot 1).

THE RUNG LADDER IS THE KERNEL'S OWN CEILING.  Each (kernel, path) pair has
its own unpaced ceiling, and the figure's x axis is this instrument's
ACHIEVED bandwidth, so the rungs are spaced on the ceiling this probe reaches
with this kernel -- not on E6's `bw_run` ladder and not on the other kernel's.
`--phase0` measures it: a 3-cell smoke (parked + unpaced) whose printed
ceiling is what goes into CEILING below, with the run directory recorded as
`ceiling_source` in every phase-1 manifest.

WHY ONE RUN PER GROUP.  A CHA occupancy event can only be programmed on
counter 0, so one invocation carries one `--cha-group`; the groups are that
many runs over the same matrix and the reducer joins them by
`target_bw_gib_s`.  Only the `occ` run's raw sample vectors are kept, so
p25 / p75 / the stall fraction come from it alone (reducer trap 2).

PREFETCHERS.  `exp_init` brackets MSR 0x1a4 per core and records
`msr_1a4_before_run` in each manifest; this runner does not touch the MSR
itself.  Expect to read back 0x20 on this host.
"""
import argparse
import json
import os
import subprocess
import sys
import time

BIN = "bin/host_bw_lat_probe"
# The wr (NT-store) family's five groups, unchanged since 2026-09-02.
GROUPS_WR = ["occ", "tor_drd", "ingress", "torq_remote", "torq_wbq"]
# The wb (self-load) family's six.  tor_drd is dropped -- IA_MISS_DRD is the
# READ chase's class and this ladder has no read victim -- and the write
# kernel's own two class windows take its place (ds section 4.2).
GROUPS_WB = ["occ", "ingress", "tor_clflush", "tor_rfo",
             "torq_remote", "torq_wbq"]
GROUPS = {"wr": GROUPS_WR, "wb": GROUPS_WB}
FAMILY = {"wr": "wrladder", "wb": "wbladder"}

# The achieved unpaced ceilings THIS instrument reached, per (kernel, arm).
#   wr: 2026-09-02, log/host_bw_lat/wrdecomp_s{1,0}mem_20260902_analysis/
#   wb: measured by --phase0 on 2026-09-03; see WB_CEILING_SOURCE.
# The ladder is 0, k/8 of the ceiling for k = 1..7, then unpaced.
CEILING = {
    "wr": {"s1mem": 102.3192, "s0mem": 76.5944},
    # MEASURED 2026-09-03 by --phase0 with --flush-insn clflush.  These are
    # about a seventh and a tenth of the NT-store ceilings above, and that IS
    # the result: CLFLUSH is architecturally ordered against other CLFLUSHes,
    # so 31 cores issuing them back to back deliver one writeback per core at
    # a time.  The ds's escape hatch (section 11 item 1, switch to CLFLUSHOPT
    # when the ceiling falls below a third of NT) was tried and REFUSED by its
    # own condition: CLFLUSHOPT reaches 49.7 / 34.0 GiB/s but inserts 0.0000
    # CLFlush-class TOR entries per flushed line, so it is not the probe's
    # opcode and not a self-load.  Falling back to clflush is what the ds says
    # to do in that case.
    "wb": {"s1mem": 15.7243, "s0mem": 7.5480},
}
# The phase-0 run directory each wb ceiling came from; written verbatim into
# every phase-1 manifest as `ceiling_source`.
WB_CEILING_SOURCE = {
    "s1mem": "log/host_bw_lat/wbsmoke_s1mem_20260903_tor_clflush",
    "s0mem": "log/host_bw_lat/wbsmoke_s0mem_20260903_tor_clflush",
}

MEMNODE = {"s1mem": 1, "s0mem": 0}
PATHNAME = {"s1mem": "P2 (S1 cores -> S1 DRAM)", "s0mem": "P4 (S1 cores -> S0 DRAM)"}

# ps(1) truncates comm to 15 characters; these are the truncated names of
# everything that owns the rig (ds section 9 danger 1).
RIG_COMMS = ("bw_run", "device_bw_lat_p", "coh_runner", "home_interf_pro",
             "tgen_test", "cacheline_state", "host_bw_lat_pro",
             "host_hdm_bw_lat", "sf_evict_ack_pr", "sf_knee_lifetim",
             "walker_probe")


def ladder(ceiling):
    return ["0"] + ["%g" % round(ceiling * k / 8.0, 1) for k in range(1, 8)] \
           + ["unpaced"]


def rig_busy():
    try:
        out = subprocess.run(["ps", "-eo", "comm="], capture_output=True,
                             text=True, timeout=20).stdout
    except Exception:
        return ["ps failed"]
    return [c for c in (l.strip() for l in out.splitlines()) if c in RIG_COMMS]


def probe_argv(arm, group, out, targets, press, flush, reps, a,
               ceiling_source=""):
    argv = [BIN, "--out-dir", out,
            "--host-node", "1", "--mem-node", str(MEMNODE[arm]),
            "--pressure-dir", press, "--victim-op", "write",
            "--targets", " ".join(targets),
            "--reps", str(reps),
            "--sample-window-s", a.sample_window_s,
            "--warmup-s", a.warmup_s,
            "--samples", a.samples,
            "--cha-group", group]
    if a.chunk_bytes:
        argv += ["--chunk-bytes", a.chunk_bytes]
    if press == "wb" and flush != "clflush":
        argv += ["--flush-insn", flush]
    if ceiling_source:
        argv += ["--ceiling-source", ceiling_source]
    return argv


def achieved_unpaced(run_dir):
    """The median achieved GiB/s of the unpaced (target -1) rows of a run."""
    import csv, statistics as st
    path = os.path.join(run_dir, "result.csv")
    if not os.path.exists(path):
        return None
    got = []
    for r in csv.DictReader(open(path, newline="")):
        try:
            if float(r["target_bw_gib_s"]) < 0:
                got.append(float(r["achieved_bw_gib_s"]))
        except (KeyError, TypeError, ValueError):
            continue
    return st.median(got) if got else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--arms", default="s1mem,s0mem",
                    help="comma list of s1mem (P2) and s0mem (P4)")
    ap.add_argument("--pressure-dir", default="wb", choices=["wr", "wb"],
                    help="wb (default) = the self-load kernel; wr = the "
                         "2026-09-02 NT-store one")
    ap.add_argument("--flush-insn", default="clflush",
                    choices=["clflush", "clflushopt", "clwb"],
                    help="the wb kernel's flush step (ds section 11 item 1)")
    ap.add_argument("--groups", default="",
                    help="default: the pressure kernel's own group set")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--stamp", default=time.strftime("%Y%m%d_%H%M%S"))
    ap.add_argument("--sample-window-s", default="2")
    ap.add_argument("--warmup-s", default="2")
    ap.add_argument("--samples", default="8000")
    ap.add_argument("--chunk-bytes", default="",
                    help="passed through; the smoothing arm uses 16384")
    ap.add_argument("--phase0", action="store_true",
                    help="measure the ceiling instead of running the ladder: "
                         "targets 0,unpaced, --reps 3, one group")
    ap.add_argument("--phase0-group", default="tor_clflush")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()

    if a.selftest:
        return selftest()

    press = a.pressure_dir
    fam = FAMILY[press]
    if press == "wb" and a.flush_insn == "clwb":
        # ds section 9 danger 6: a different opcode is not a self-load, and its
        # rows must not land in the wb family's directories.
        fam = "wbclwb"
    arms = [x for x in a.arms.split(",") if x]
    for arm in arms:
        if arm not in MEMNODE:
            sys.exit("unknown arm %r (s1mem|s0mem)" % arm)

    if a.phase0:
        cells = [(arm, a.phase0_group,
                  "log/host_bw_lat/%ssmoke_%s_%s_%s"
                  % (fam[:2], arm, a.stamp, a.phase0_group),
                  probe_argv(arm, a.phase0_group,
                             "log/host_bw_lat/%ssmoke_%s_%s_%s"
                             % (fam[:2], arm, a.stamp, a.phase0_group),
                             ["0", "unpaced"], press, a.flush_insn, a.reps, a))
                 for arm in arms]
        print("[plan] PHASE 0: %d runs x 2 rungs x %d reps, kernel=%s flush=%s"
              % (len(cells), a.reps, press, a.flush_insn))
    else:
        groups = [x for x in a.groups.split(",") if x] or GROUPS[press]
        cells = []
        for arm in arms:
            c = CEILING[press][arm]
            if c is None:
                sys.exit("REFUSED: no ceiling for %s/%s -- run --phase0 first "
                         "and write the number into CEILING[%r][%r]"
                         % (press, arm, press, arm))
            tg = ladder(c)
            for g in groups:
                out = "log/host_bw_lat/%s_%s_%s_%s" % (fam, arm, a.stamp, g)
                cells.append((arm, g, out,
                              probe_argv(arm, g, out, tg, press, a.flush_insn,
                                         a.reps, a,
                                         WB_CEILING_SOURCE.get(arm, "")
                                         if press == "wb" else "")))
            print("[plan] %-32s ceiling %.1f GiB/s  rungs: %s"
                  % (PATHNAME[arm], c, " ".join(tg)))
        print("[plan] %d runs x 9 rungs x %d reps = %d cells"
              % (len(cells), a.reps, len(cells) * 9 * a.reps))

    if a.dry_run:
        for _, _, _, argv in cells:
            print("  " + " ".join(argv))
        return 0

    busy = rig_busy()
    if busy:
        sys.exit("REFUSED: the rig is busy: %s" % ", ".join(sorted(set(busy))))

    manifest = {"stamp": a.stamp, "arms": arms, "pressure_dir": press,
                "flush_insn": a.flush_insn, "family": fam,
                "reps": a.reps, "phase0": bool(a.phase0),
                "ceiling": CEILING[press], "cells": []}
    rc_worst = 0
    t0 = time.time()
    for i, (arm, g, out, argv) in enumerate(cells):
        print("\n[%d/%d] %s %s -> %s" % (i + 1, len(cells), arm, g, out),
              flush=True)
        t = time.time()
        rc = subprocess.call(argv)
        dt = time.time() - t
        rec = {"arm": arm, "group": g, "out": out, "argv": argv, "rc": rc,
               "elapsed_s": dt}
        if a.phase0:
            rec["achieved_unpaced_gib_s"] = achieved_unpaced(out)
            print("      rc=%d  %.1f s  UNPACED CEILING = %s GiB/s"
                  % (rc, dt, rec["achieved_unpaced_gib_s"]), flush=True)
        else:
            print("      rc=%d  %.1f s" % (rc, dt), flush=True)
        manifest["cells"].append(rec)
        rc_worst = max(rc_worst, rc)
    manifest["elapsed_s"] = time.time() - t0
    manifest["rc_worst"] = rc_worst

    mdir = "log/host_bw_lat/%s_%s_runner" % (fam, a.stamp)
    os.makedirs(mdir, exist_ok=True)
    with open(os.path.join(mdir, "runner.json"), "w") as f:
        json.dump(manifest, f, indent=2)
    print("\n[done] worst rc = %d, %.1f s, runner manifest in %s"
          % (rc_worst, manifest["elapsed_s"], mdir))
    if a.phase0:
        print("\n[phase0] write these into CEILING[%r] and "
              "WB_CEILING_SOURCE:" % press)
        for c in manifest["cells"]:
            print("    %-7s %s   # %s" % (c["arm"],
                                          c["achieved_unpaced_gib_s"],
                                          c["out"]))
    return rc_worst


def selftest():
    """No hardware: the ladder arithmetic and the family/group wiring."""
    bad = 0

    def check(c, msg):
        nonlocal bad
        if not c:
            bad += 1
            print("FAIL: %s" % msg)

    lad = ladder(102.3192)
    check(len(lad) == 9, "ladder is 9 rungs, got %d" % len(lad))
    check(lad[0] == "0", "rung 0 is parked, got %r" % lad[0])
    check(lad[-1] == "unpaced", "last rung is unpaced, got %r" % lad[-1])
    mids = [float(x) for x in lad[1:-1]]
    check(mids == sorted(mids), "rungs ascend: %s" % mids)
    check(abs(mids[3] - 102.3192 / 2) < 0.05,
          "rung 4 is half the ceiling, got %s" % mids[3])
    check(abs(mids[-1] - 102.3192 * 7 / 8) < 0.05,
          "rung 8 is 7/8 the ceiling, got %s" % mids[-1])
    # a 3-rung ladder is not a thing here: every arm gets the same nine
    check(len(ladder(1.0)) == 9, "a small ceiling still gives 9 rungs")

    check(GROUPS["wb"].count("tor_clflush") == 1 and
          GROUPS["wb"].count("tor_rfo") == 1,
          "the wb group set carries both write class windows")
    check("tor_drd" not in GROUPS["wb"],
          "tor_drd is a READ class and has no place in the wb set")
    check("tor_drd" in GROUPS["wr"], "the wr set is unchanged")
    check(FAMILY["wb"] != FAMILY["wr"],
          "the two kernels write different directory families")
    check(len(set(GROUPS["wb"])) == len(GROUPS["wb"]), "no duplicate groups")

    class A:  # noqa: the argparse namespace probe_argv reads
        sample_window_s = "2"; warmup_s = "2"; samples = "8000"
        chunk_bytes = ""
    argv = probe_argv("s0mem", "tor_clflush", "/tmp/x", ["0", "unpaced"],
                      "wb", "clflush", 3, A(), "log/phase0")
    check("--mem-node" in argv and argv[argv.index("--mem-node") + 1] == "0",
          "s0mem is --mem-node 0")
    check("--flush-insn" not in argv,
          "the default flush instruction is not passed (the probe's default)")
    check(argv[argv.index("--ceiling-source") + 1] == "log/phase0",
          "ceiling_source is passed through")
    argv2 = probe_argv("s1mem", "occ", "/tmp/x", ["0"], "wb", "clwb", 1, A())
    check(argv2[argv2.index("--flush-insn") + 1] == "clwb",
          "a non-default flush instruction IS passed")
    argv3 = probe_argv("s1mem", "occ", "/tmp/x", ["0"], "wr", "clflush", 1, A())
    check("--flush-insn" not in argv3,
          "the wr kernel never carries --flush-insn")

    print("selftest: %s" % ("FAILED (%d)" % bad if bad else "ok"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
