#!/usr/bin/env python3
"""h2d_snoop_witness - is the host actually SNOOPING the device, or is that an inference?

File:        python/experiments/sf_cliff_two_sided/h2d_snoop_witness.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Experiment B shows the device's serialized latency rising when host cores
    overflow their L2s, and only in the regime where the device is serving its
    own DCOH cache.  A DCOH hit never leaves the FPGA, so the only way it can
    get slower is if it stops being a hit -- i.e. if the host invalidated the
    line.  That is a sound inference, but it is still an inference.

    THIS TURNS IT INTO A COUNT.  `uncore_cxldp/event=0x2,umask=0x1/` and
    `uncore_cxlcm/event=0x2,umask=0x41/` count beats on the CXL.cache **H2D
    request** channel -- host-to-device requests, which on this link means
    SNOOPS TOWARD THE DEVICE.  They live on socket 1 (the
    device's socket, cpumask 32) and have no perf alias, so they are programmed
    by raw encoding.

    The host antagonist never touches the device's buffer, so in these cells an
    H2D request can only be the host invalidating a line the device holds.  Per
    device op, that number is the witness:

        solo         ~0 per op      nothing to invalidate, nobody invalidating
        co @2 MiB    ?              maximum SF OCCUPANCY, no host eviction churn
        co @4 MiB    ?              same occupancy, maximum host eviction churn

    WHY perf AND NOT bw_run --imc.  The iMC counters are socket-wide, so a host
    antagonist thrashing 128 MiB floods them: the co arm reads
    `imc_cas_rd_per_op = 315` and the WORK-IDLE subtraction goes negative.  The
    CXL H2D channel has no such problem -- the antagonist cannot generate a beat
    on it.  These cells therefore run with --no-imc and let perf own the PMU.

Usage:
    sudo python3 python/experiments/sf_cliff_two_sided/h2d_snoop_witness.py \
        --out-dir log/sf_cliff_two_sided/<stamp>/C_h2d_witness
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import subprocess
import sys
import time

_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(_HERE, "..", "..", "bandwidth"))
sys.path.insert(0, _HERE)

from bw_sweep import DEFAULT_BDF, enable_bar, preflight_exclusive, reserve_hugepages  # noqa: E402
from bw_contention import start_bg, stop_bg  # noqa: E402
from dev_victim_sweep import (  # noqa: E402
    KiB, MiB, DEV_MAX_TIMES, WARMUP_S, WINDOW_MIN_ALLOC, expand_cpus, loops_for,
    unfreeze_uncore_pmon, pin_uncore,
)

# Raw encodings, deliberately: these two have no perf alias on this part.
# The encodings are as measured, not as documented.
EVENTS = ["uncore_cxldp/event=0x2,umask=0x1/",
          "uncore_cxlcm/event=0x2,umask=0x41/"]


def host_bg_argv(bin_dir, bdf, cpus, host_f, target, ms, csv, tag):
    c = expand_cpus(cpus)
    n = len(c.split(","))
    return ["sudo", os.path.join(bin_dir, "bw_run"), "--bdf", bdf,
            "--actor", "host", "--dir", "rd", "--target", target,
            "--setup", "none", "--ws-bytes", str(n * host_f), "--hp", "2M",
            "--cpus", c, "--op-socket", target.split(":")[-1],
            "--duration-ms", str(ms), "--case", "h2d.hostbg", "--tag", tag,
            "--notes", "exp=C;role=antagonist;hostF=%d" % host_f, "--csv", csv]


def dev_argv(bin_dir, bdf, hint, window, mode, case, tag, notes, csv):
    argv = ["sudo", os.path.join(bin_dir, "bw_run"), "--bdf", bdf,
            "--actor", "device", "--dir", "rd", "--hint", hint,
            "--target", "dram:1", "--setup", "cold",
            "--ws-bytes", str(max(WINDOW_MIN_ALLOC, window)),
            "--window-bytes", str(window), "--hp", "2M",
            "--loops", str(loops_for(window, hint, mode)),
            "--max-times", str(DEV_MAX_TIMES), "--chain", "queued"]
    if mode == "lat":
        argv += ["--serialize"]
    return argv + ["--case", case, "--tag", tag, "--notes", notes, "--csv", csv]


def run_with_perf(argv, log_path):
    """perf stat -a around exactly the device cell.  Returns (rc, counts, ops).

    SEMICOLON, NOT COMMA, as the field separator. These two events have no perf
    alias, so they are named by raw encoding -- and a raw encoding CONTAINS a
    comma (`uncore_cxldp/event=0x2,umask=0x1/`). With `-x,` the event name is
    split across two fields, every downstream index is off by one, and the
    parse silently reads the run-time as the count.

    Only lines naming one of our events are parsed. bw_run writes plenty of its
    own diagnostics to the same stream and several of them contain separators."""
    perf = ["sudo", "perf", "stat", "-a", "-x;", "-e", ",".join(EVENTS), "--"]
    p = subprocess.run(perf + argv, capture_output=True, text=True)
    with open(log_path, "a") as f:
        f.write("$ %s\n" % " ".join(perf + argv))
        f.write(p.stdout)
        f.write(p.stderr)
    counts = {}
    for line in (p.stderr + "\n" + p.stdout).splitlines():
        if "uncore_cxl" not in line or ";" not in line:
            continue
        parts = line.split(";")
        if len(parts) < 3:
            continue
        ev = parts[2].split("/")[0]           # uncore_cxldp / uncore_cxlcm
        try:
            counts[ev] = float(parts[0])      # "<not counted>" -> nan
        except ValueError:
            counts[ev] = float("nan")
    m = re.search(r"completed=(\d+)", p.stdout)
    ops = int(m.group(1)) if m else None
    return p.returncode, counts, ops


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default=DEFAULT_BDF)
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--hint", default="shared")
    ap.add_argument("--window", type=int, default=256 * KiB)
    ap.add_argument("--mode", default="lat", choices=("lat", "bw"))
    ap.add_argument("--host-fs", default="2097152,4194304")
    ap.add_argument("--host-cpus", default="32-63")
    ap.add_argument("--host-target", default="dram:1")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--bg-ms", type=int, default=25000)
    ap.add_argument("--force-shared", action="store_true")
    a = ap.parse_args()

    if not preflight_exclusive(a.force_shared):
        return 2
    raw = os.path.join(a.out_dir, "raw")
    os.makedirs(raw, exist_ok=True)
    csv = os.path.join(a.out_dir, "h2d_witness.csv")
    host_fs = [int(x) for x in a.host_fs.split(",") if x.strip()]
    nhost = len(expand_cpus(a.host_cpus).split(","))
    reserve_hugepages([{"ws": nhost * max(host_fs)}, {"ws": 8 * MiB}])
    enable_bar(a.bdf)
    unfreeze_uncore_pmon()
    pin_uncore(True)

    rows = []
    try:
        for rep in range(1, a.reps + 1):
            for host_f in [0] + host_fs:
                arm = "solo" if host_f == 0 else "co%dK" % (host_f // KiB)
                tag = "h2d_%s_%dK_%s_rep%d" % (a.hint, a.window // KiB, arm, rep)
                log = os.path.join(raw, tag + ".log")
                bg = None
                if host_f:
                    bg = start_bg(host_bg_argv(a.bin_dir, a.bdf, a.host_cpus,
                                               host_f, a.host_target, a.bg_ms,
                                               csv, tag + "_bg"),
                                  os.path.join(raw, tag + ".bg.log"))
                    time.sleep(WARMUP_S)
                rc, counts, ops = run_with_perf(
                    dev_argv(a.bin_dir, a.bdf, a.hint, a.window, a.mode,
                             "h2d.%s.%s.%dK.%s" % (a.hint, a.mode,
                                                   a.window // KiB, arm),
                             tag,
                             "exp=C;hint=%s;mode=%s;window=%d;arm=%s;rep=%d;"
                             "hostF=%d" % (a.hint, a.mode, a.window, arm, rep,
                                           host_f),
                             csv), log)
                if bg is not None:
                    stop_bg(bg, os.path.join(raw, tag + ".bg.log"))
                row = {"rep": rep, "arm": arm, "host_f": host_f, "rc": rc,
                       "ops": ops, "counts": counts}
                rows.append(row)
                per = {k: (v / ops if ops else float("nan"))
                       for k, v in counts.items()}
                print("[h2d] rep%d %-8s rc=%d ops=%s  %s" %
                      (rep, arm, rc, ops,
                       "  ".join("%s=%.4g/op" % (k.split("/")[0], v)
                                 for k, v in per.items())))
    finally:
        pin_uncore(False)

    with open(os.path.join(a.out_dir, "h2d_witness.json"), "w") as f:
        json.dump({"generated_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
                   "hint": a.hint, "window": a.window, "mode": a.mode,
                   "host_cpus": a.host_cpus, "host_target": a.host_target,
                   "events": EVENTS, "rows": rows}, f, indent=2)
        f.write("\n")
    print("[h2d] -> %s" % a.out_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
