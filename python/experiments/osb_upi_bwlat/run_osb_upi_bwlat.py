#!/usr/bin/env python3
"""Drive an osb_upi_bwlat campaign, one rep per invocation of the probe.

Design spec: doc/specs/2026-08-28-osb-upi-bwlat-ds.zh.md.

WHY A REP IS ONE PROCESS. ds section 4.2 makes `rep` the outermost loop and
plan Task 11 asks for a reduce/gate check after each one. Running each rep as
its own process gives that for free: the run is inspectable while it is still
going, an interrupted campaign loses at most one rep, and a resumed campaign
never appends to a half-written cell -- which the reducer refuses anyway.

WHAT THIS OWNS, and what it deliberately does not:
  * the repo-wide rig lock, the conflicting-process check and the disk check;
  * recording MSR 0x1a4 as-found BEFORE anything runs, and again after;
  * the per-rep seed, so the cell order of rep k is reproducible on its own;
  * calling the reducer.
It owns NO measurement policy. Gate thresholds, window sizes and the rate
ladder are the probe's arguments and live in the run manifest, not here.

  sudo python3 python/experiments/osb_upi_bwlat/run_osb_upi_bwlat.py \\
      --map-in log/addr_map/<...>/addr_map.txt --cha-x 15 \\
      --dirs off,fwd,rev,bidir --rates parked,0.10,0.25,0.50,0.75,0.90,unpaced \\
      --passes O,Q --reps 7 --calibration <phase1>/calibration.json \\
      --out-dir log/osb_upi_bwlat/<ts>_formal
"""

import argparse
import datetime
import json
import os
import shutil
import subprocess
import sys

LOCK = "/tmp/cxl_hw.lock"
BIN = "bin/osb_upi_bwlat_probe"
CONFLICT = ("_probe", "pcm", "coh_runner", "cacheline_state_latency",
            "bw_run", "hi_sfb")


def sh(cmd):
    return subprocess.run(cmd, shell=True, capture_output=True,
                          text=True).stdout.strip()


def preflight(out_dir, min_gib=4.0):
    """Refuse before touching the machine, not halfway through a campaign."""
    if os.geteuid() != 0:
        sys.exit("REFUSED: this needs root (MSR, hugepages, mlock)")
    if not os.path.exists(BIN):
        sys.exit(f"REFUSED: {BIN} not built -- run `make osb_upi_bwlat_probe`")

    # THE RIG IS A SINGLETON. The CHA PMU and the uncore perf boxes are shared
    # hardware: a second experiment reprogramming them mid-window does not
    # fail, it silently changes what this run is counting.
    ps = sh("ps -eo comm,args")
    hits = [ln for ln in ps.splitlines()
            if any(c in ln for c in CONFLICT) and "osb_upi_bwlat" not in ln]
    if hits:
        sys.exit("REFUSED: another experiment appears to be running:\n  " +
                 "\n  ".join(hits[:5]))

    free = shutil.disk_usage(os.path.dirname(out_dir) or ".").free / 2**30
    if free < min_gib:
        sys.exit(f"REFUSED: only {free:.1f} GiB free, want {min_gib}")

    return {
        "msr_1a4_as_found": sh("rdmsr -a 0x1a4 | sort -u | tr '\\n' ' '"),
        "msr_2ff0_pkg0": sh("rdmsr -p 0 0x2ff0"),
        "msr_2ff0_pkg1": sh("rdmsr -p 32 0x2ff0"),
        "upi_pmus": sh("ls -d /sys/bus/event_source/devices/uncore_upi_* "
                       "| tr '\\n' ' '"),
        "uname": sh("uname -r"),
        "boot_id": sh("cat /proc/sys/kernel/random/boot_id"),
        "git_sha": sh("git rev-parse --short HEAD"),
        "git_dirty": sh("git status --porcelain | wc -l"),
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--map-in", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--cha-x", type=int, default=15)
    ap.add_argument("--cha-z", type=int, default=31)
    ap.add_argument("--regimes", default="gdir,hitme")
    ap.add_argument("--dirs", default="off,fwd,rev,bidir")
    ap.add_argument("--rates", default="parked,unpaced")
    ap.add_argument("--passes", default="O")
    ap.add_argument("--reps", type=int, default=1)
    ap.add_argument("--seed", type=int, default=20260828)
    ap.add_argument("--calibration", default=None,
                    help="Phase-1 calibration.json; its frozen values become "
                         "the probe's arguments and are copied into the run. "
                         "It must carry traffic_class=peer_memory_cold_read: "
                         "a clean-E calibration is REFUSED, not adapted")
    ap.add_argument("--fwd-reader-cpus", default=None,
                    help="S1 cores that cold-read the node-0 pool; the "
                         "probe's own 16-core default is used when unset")
    ap.add_argument("--rev-reader-cpus", default=None,
                    help="S0 cores that cold-read the node-1 pool")
    # 65536, not 24576. At ~90 GiB/s over 16 readers one reader retires about
    # 91 M lines/s, so a 360 us slice needs ~33 k lines from it before the
    # warm-up prefix. A short shard `exhausted`s mid-slice and G_DATA voids
    # the cell -- that is how the previous campaign lost 27 of 28 unpaced
    # rev/bidir cells.
    ap.add_argument("--press-lines-per-reader", type=int, default=65536)
    ap.add_argument("--probe-lines", type=int, default=128)
    ap.add_argument("--micro-windows", type=int, default=40)
    ap.add_argument("--micro-window-us", type=float, default=450.0)
    ap.add_argument("--warmup-ops", type=int, default=128)
    ap.add_argument("--ceiling-fwd-mops", type=float, default=0.0)
    ap.add_argument("--ceiling-rev-mops", type=float, default=0.0)
    ap.add_argument("--extra", default="", help="passed through verbatim")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    if a.calibration:
        with open(a.calibration) as fh:
            cal = json.load(fh)
        # A CALIBRATION IS TIED TO ITS TRAFFIC CLASS. The retired clean-E
        # ceilings are roughly a tenth of the cold read's, so applying one
        # here would put every fractional rung of the ladder at a target the
        # machine passes without pacing -- a seven-rung ladder collapsing to
        # one x point, which is exactly the failure the 2026-08-28 campaign
        # already had for a different reason. Refuse rather than adapt.
        tc = cal.get("traffic_class")
        if tc != "peer_memory_cold_read":
            sys.exit(f"REFUSED: {a.calibration} has traffic_class={tc!r}, "
                     f"expected 'peer_memory_cold_read'. A clean-E "
                     f"calibration is not convertible: its ceilings belong "
                     f"to a retired traffic class an order of magnitude "
                     f"slower. Re-run Phase 1.")
        for k, v in cal.get("frozen", {}).items():
            if hasattr(a, k) and not isinstance(getattr(a, k), str):
                setattr(a, k, type(getattr(a, k))(v))

    os.makedirs(a.out_dir, exist_ok=True)
    env = preflight(a.out_dir)
    with open(os.path.join(a.out_dir, "campaign.json"), "w") as fh:
        json.dump({"argv": sys.argv, "env": env,
                   "started_utc": datetime.datetime.utcnow().isoformat() + "Z",
                   "args": vars(a)}, fh, indent=2)

    rc_all = 0
    for rep in range(a.reps):
        run = os.path.join(a.out_dir, f"rep{rep:02d}")
        cmd = [
            "flock", "-n", LOCK, f"./{BIN}",
            "--map-in", a.map_in, "--cha-x", str(a.cha_x),
            "--cha-z", str(a.cha_z),
            "--regimes", a.regimes, "--dirs", a.dirs, "--rates", a.rates,
            "--passes", a.passes, "--reps", "1",
            # THE PER-REP SEED. rep k gets its own reproducible cell order;
            # replaying one rep does not require replaying the campaign.
            "--seed", str(a.seed + rep),
            "--press-lines-per-reader", str(a.press_lines_per_reader),
            "--probe-lines", str(a.probe_lines),
            "--micro-windows", str(a.micro_windows),
            "--micro-window-us", str(a.micro_window_us),
            "--warmup-ops", str(a.warmup_ops),
            "--out-dir", run,
        ]
        if a.fwd_reader_cpus:
            cmd += ["--fwd-reader-cpus", a.fwd_reader_cpus]
        if a.rev_reader_cpus:
            cmd += ["--rev-reader-cpus", a.rev_reader_cpus]
        if a.ceiling_fwd_mops:
            cmd += ["--ceiling-fwd-mops", str(a.ceiling_fwd_mops)]
        if a.ceiling_rev_mops:
            cmd += ["--ceiling-rev-mops", str(a.ceiling_rev_mops)]
        if a.extra:
            cmd += a.extra.split()
        if a.dry_run:
            cmd.append("--dry-run")

        print(f"=== rep {rep} ===\n{' '.join(cmd)}", flush=True)
        p = subprocess.run(cmd)
        if p.returncode != 0:
            print(f"rep {rep} exited {p.returncode}", file=sys.stderr)
            rc_all = p.returncode
            if p.returncode == 1:
                break            # a refusal: do not keep hammering the rig

    # Merge the reps into one result.csv so the reducer sees the campaign.
    merged = os.path.join(a.out_dir, "result.csv")
    header = None
    with open(merged, "w") as out:
        for rep in range(a.reps):
            src = os.path.join(a.out_dir, f"rep{rep:02d}", "result.csv")
            if not os.path.exists(src):
                continue
            with open(src) as fh:
                lines = fh.read().splitlines()
            if not lines:
                continue
            if header is None:
                header = lines[0]
                out.write(header + "\n")
            elif lines[0] != header:
                sys.exit(f"REFUSED: {src} has a different schema header")
            for ln in lines[1:]:
                # The per-rep processes each numbered their own rep 0; restore
                # the campaign's rep index so the reducer can group by it.
                f = ln.split(",")
                f[2] = str(rep)
                out.write(",".join(f) + "\n")

    print(f"\nmerged -> {merged}")
    if not a.dry_run and header:
        subprocess.run([sys.executable,
                        os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                     "reduce_osb_upi_bwlat.py"),
                        "--run", a.out_dir])
    print("\nMSR 0x1a4 as found before the campaign:",
          env["msr_1a4_as_found"])
    print("MSR 0x1a4 now:", sh("rdmsr -a 0x1a4 | sort -u | tr '\\n' ' '"))
    return rc_all


if __name__ == "__main__":
    sys.exit(main())
