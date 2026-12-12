#!/usr/bin/env python3
"""device_admission --experiment replacement: the campaign driver.

Design authority (methodology; no measured number may be quoted from it):
  doc/specs/2026-09-08-device-allocation-replacement-ds.zh.md
  doc/specs/2026-09-08-device-admission-plan.zh.md          (task order)
Results owner: doc/opened_issues/device_admission/README.md

WHAT IT DOES

  For each (row, op, B, seed, rep block) it spawns one bin/device_admission_probe
  that runs `--trials` cold trials of BOTH arms, interleaved AB/BA, over the same
  target set T. One probe process per cell keeps the 1 GiB window, the DCOH
  state and the counters in one address space.

  Around the whole campaign it takes the box-wide rig lock, enables the BAR,
  brackets the hardware prefetchers, and records the as-found MSR values. It
  refuses to start while another rig binary is alive: the FPGA, the CHA PMU and
  the iMC boxes are singletons.

THE BUCKET MAP IS AN INPUT, NOT A GUESS. --geometry points at a dcoh_geometry
run's geometry.json; the bucket bits, the kernel (tag) bits and W are read from
it and passed through to the probe, which re-checks that they mesh with the
stated capacity. Nothing here extrapolates the map onto an unclassified PA bit.
"""
import argparse
import datetime
import fcntl
import json
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", ""))
from lib.prefetch_msr import PrefetchBracket            # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
PROBE = os.path.join(REPO, "bin", "device_admission_probe")
LOGDIR = os.path.join(REPO, "log", "device_admission")
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")
BDF = "0000:bd:00.1"
DEFAULT_GEOM = os.path.join(REPO, "log", "dcoh_geometry",
                            "geom_20260825_161026", "geometry.json")

# `comm` is 15 bytes, so every name here is <= 15 characters or it matches
# nothing and the tenant check silently becomes a no-op.
RIG_BINS = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|walker_probe"
    r"|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr"
    r"|hitme_s1_batch_|hitme_bwlat_pro|cha_imc_bottlen|imc_pa_map_prob"
    r"|dram_bwlat_prob|dram_rw_bwlat_p|rsf_ws_bwlat_pr|osb_upi_bwlat_p"
    r"|dcoh_geom_probe|device_admissio)$")

# ds section 4: the batch ladder, the three read ops, the two homes.
BATCHES = [1024, 2048, 4096]
OPS = ["rd_shared", "rd_owned", "rd_nc"]
ROWS = {"path2": "d__s1dram", "path4": "d__s0dram"}


def die(msg):
    print(msg if msg.startswith("REFUSED") else "REFUSED: " + msg, file=sys.stderr)
    sys.exit(1)


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def tenants():
    out = sh(["ps", "-eo", "pid,comm"]).stdout.splitlines()
    return [l.strip() for l in out[1:]
            if RIG_BINS.match(l.strip().split(None, 1)[-1])]


def take_rig_lock(stamp):
    """Take the box-wide flock and LEAK the fd, so the kernel holds it for the
    life of the process and releases it even on SIGKILL."""
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)
    fd = os.open(RIGLOCK, os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        die("another campaign holds the box-wide rig lock %s\n  %s"
            % (RIGLOCK, open(RIGLOCK).read().strip().splitlines()[-1:]))
    prev = open(RIGLOCK).read().strip()
    if prev:
        print("[rig] %s carries %d line(s) of history and its flock was FREE "
              "-- a finished campaign, not a holder. Last line:\n      %s"
              % (RIGLOCK, len(prev.splitlines()), prev.splitlines()[-1]), flush=True)
    os.write(fd, ("claude device_admission replacement: run=%s, %s\n"
                  % (stamp, datetime.datetime.now(
                      datetime.timezone.utc).isoformat())).encode())
    return fd


def enable_bar(bdf):
    cur = sh(["setpci", "-s", bdf, "COMMAND"]).stdout.strip()
    if not cur:
        die("cannot read PCIe COMMAND for %s (is the BDF right? need root?)" % bdf)
    if int(cur, 16) & 0x6 != 0x6:
        sh(["setpci", "-s", bdf, "COMMAND=0x006"])
    return sh(["setpci", "-s", bdf, "COMMAND"]).stdout.strip()


def load_geometry(path, hint="shared"):
    """Bucket bits, kernel (tag) bits and W, from a dcoh_geometry artifact.

    The artifact carries one block per hint. They agreed on this machine, but
    that is a measured fact, not a guarantee: read the block asked for and
    refuse a file whose own consistency gate did not pass."""
    try:
        g = json.load(open(path))
    except OSError as e:
        die("cannot read the geometry artifact %s (%s).\n"
            "  Pass --geometry with a dcoh_geometry run's geometry.json." % (path, e))
    if hint not in g:
        die("geometry artifact %s has no '%s' block (has: %s)"
            % (path, hint, ", ".join(sorted(g))))
    b = g[hint]
    if b.get("verdict") != "consistent":
        die("geometry artifact %s block '%s' has verdict '%s', not 'consistent'.\n"
            "  An inconsistent bucket map cannot construct T and P." % (path, hint, b.get("verdict")))
    bucket = sorted(int(x) for x in b["bucket_bits"])
    tag = sorted(int(x) for x in b["kernel_bits"])
    ways = int(b["W"])
    cap = int(b["cap_check"])
    if ways << len(bucket) != cap:
        die("geometry artifact %s block '%s' does not mesh: %d ways << %d bits != %d"
            % (path, hint, ways, len(bucket), cap))
    return {"bucket": bucket, "tag": tag, "ways": ways, "lines": cap,
            "path": path, "hint_block": hint}


def cell_dir(root, row, op, b, seed, rep):
    return os.path.join(root, "%s__%s__b%d__s%d__r%d" % (row, op, b, seed, rep))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--paths", default="path2",
                    help="comma list of path2 (LS-homed, the default) and path4 (RS-homed)")
    ap.add_argument("--ops", default=",".join(OPS))
    ap.add_argument("--batches", default=",".join(str(x) for x in BATCHES))
    ap.add_argument("--seeds", default="1,2,3", help="target seeds (ds section 4: at least 3)")
    ap.add_argument("--reps", type=int, default=5, help="rep blocks (ds section 4)")
    ap.add_argument("--trials", type=int, default=20, help="cold trials per arm per cell")
    ap.add_argument("--geometry", default=DEFAULT_GEOM)
    ap.add_argument("--geom-hint", default="shared")
    ap.add_argument("--bdf", default=BDF)
    ap.add_argument("--ctrl-cpu", type=int, default=4)
    ap.add_argument("--counter-group", default="prq", choices=["prq", "none"])
    ap.add_argument("--pmon-socket", type=int, default=None,
                    help="socket whose CHAs are read. Default: the home socket of --paths. "
                         "For a FAR home (path4) the device's PRQ_NON_IOSF class does not "
                         "appear at the home at all -- it arrives there on another ingress "
                         "class -- so the requester's socket (1) is what carries the census.")
    ap.add_argument("--calibrate", action="store_true",
                    help="run the destructive state witnesses only (ds section 3 step 4)")
    ap.add_argument("--stamp", default=None)
    ap.add_argument("--dry-run", action="store_true", help="print the matrix, touch no hardware")
    ap.add_argument("--allow-tenants", action="store_true")
    args = ap.parse_args()

    if not os.path.exists(PROBE):
        die("%s is missing -- run `make device_admission_probe`" % PROBE)
    geom = load_geometry(args.geometry, args.geom_hint)
    paths = [p.strip() for p in args.paths.split(",") if p.strip()]
    for p in paths:
        if p not in ROWS:
            die("--paths takes path2 and/or path4, not %r" % p)
    ops = [o.strip() for o in args.ops.split(",") if o.strip()]
    batches = [int(x) for x in args.batches.split(",") if x.strip()]
    seeds = [int(x) for x in args.seeds.split(",") if x.strip()]

    stamp = args.stamp or datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    root = os.path.join(LOGDIR, stamp)

    # ds section 4 item 4: the seed/order plan is fixed BEFORE the run, and every
    # planned cell is kept -- a cell is never dropped after its numbers are seen.
    cells = []
    for p in paths:
        for rep in range(1, args.reps + 1):
            for b in batches:
                for op in ops:
                    for si, seed in enumerate(seeds):
                        cells.append(dict(path=p, row=ROWS[p], op=op, b=b,
                                          seed=seed, rep=rep,
                                          order="ab" if (rep + si) % 2 == 0 else "ba"))
    print("[plan] %d cells x %d trials x 2 arms = %d measured batches"
          % (len(cells), args.trials, len(cells) * args.trials * 2))
    print("[plan] geometry %s block=%s: %d bucket bits, %d tag bits, W=%d, %d lines"
          % (geom["path"], geom["hint_block"], len(geom["bucket"]),
             len(geom["tag"]), geom["ways"], geom["lines"]))
    if args.dry_run:
        for c in cells[:12]:
            print("   %(path)s %(row)s %(op)-9s B=%(b)-5d seed=%(seed)d rep=%(rep)d order=%(order)s" % c)
        if len(cells) > 12:
            print("   ... %d more" % (len(cells) - 12))
        return 0

    if os.geteuid() != 0:
        die("needs root (MMIO via sysfs resourceN, /dev/cpu/*/msr, 1 GiB hugetlb)")
    alive = tenants()
    if alive and not args.allow_tenants:
        die("another rig binary is alive; it owns the FPGA and/or the CHA PMU:\n  "
            + "\n  ".join(alive))

    os.makedirs(root, exist_ok=True)
    rig_fd = take_rig_lock(stamp)                        # leaked on purpose
    cmdval = enable_bar(args.bdf)

    common = ["--bdf", args.bdf,
              "--experiment", "replacement",
              "--bucket-bits", ",".join(str(x) for x in geom["bucket"]),
              "--tag-bits", ",".join(str(x) for x in geom["tag"]),
              "--ways", str(geom["ways"]),
              "--hmc-lines", str(geom["lines"]),
              "--geom-artifact", geom["path"],
              "--ctrl-cpu", str(args.ctrl_cpu),
              "--counter-group", args.counter_group]
    if args.pmon_socket is not None:
        common += ["--pmon-socket", str(args.pmon_socket)]

    manifest = dict(stamp=stamp, argv=sys.argv, geometry=geom,
                    pcie_command=cmdval, cells=len(cells),
                    trials=args.trials, bdf=args.bdf,
                    started=datetime.datetime.now(datetime.timezone.utc).isoformat())

    # ds section 9 (inherited from the window spec): record the as-found 0x1a4,
    # disable the prefetchers for the campaign, restore the value that WAS
    # there -- not a constant. This host reads back 0x20 (the L2 AMP prefetcher
    # already off), so writing 0x0 would ENABLE something.
    #
    # The measured traffic here is device-side CXL.cache, which no host
    # prefetcher can touch; the bracket is kept anyway so this campaign's
    # machine state matches every other bandwidth campaign in the repo.
    pf = PrefetchBracket()
    as_found = pf.read_all()
    if any(v & 0x2F == 0x2F for v in as_found.values()):
        die("MSR 0x1a4 already reads 0x2f on some core -- a killed run left the\n"
            "  prefetchers off. Restore before measuring:\n"
            "    for c in $(seq 0 127); do sudo wrmsr -p $c 0x1a4 0x20; done")
    manifest["msr_1a4_before_run"] = sorted(set("0x%x" % v for v in as_found.values()))

    nbad = 0
    try:
        pf.arm()
        pf.dirty = True
        with open(os.path.join(root, "campaign.json"), "w") as f:
            json.dump(manifest, f, indent=2, default=str)
        for i, c in enumerate(cells, 1):
            out = cell_dir(root, c["row"], c["op"], c["b"], c["seed"], c["rep"])
            cmd = [PROBE] + common + [
                "--row", c["row"], "--op", c["op"],
                "--batch-lines", str(c["b"]),
                "--target-seed", str(c["seed"]),
                "--rep", str(c["rep"]),
                "--order", c["order"],
                "--trials", str(args.trials),
                "--out-dir", out]
            if args.calibrate:
                cmd.append("--calibrate")
            t0 = datetime.datetime.now()
            r = sh(cmd)
            dt = (datetime.datetime.now() - t0).total_seconds()
            tail = (r.stdout or "").strip().splitlines()
            note = tail[-1] if tail else (r.stderr or "").strip().splitlines()[-1:]
            print("[%3d/%d] %s %-9s B=%-5d seed=%d rep=%d rc=%d %6.1fs  %s"
                  % (i, len(cells), c["path"], c["op"], c["b"], c["seed"], c["rep"],
                     r.returncode, dt, note), flush=True)
            with open(os.path.join(out + ".log"), "w") as f:
                f.write(r.stdout or "")
                f.write("\n--- stderr ---\n")
                f.write(r.stderr or "")
            if r.returncode != 0:
                nbad += 1
                for line in (r.stderr or "").strip().splitlines()[-6:]:
                    print("        " + line, file=sys.stderr)
    finally:
        pf.restore()

    manifest["finished"] = datetime.datetime.now(datetime.timezone.utc).isoformat()
    manifest["cells_failed"] = nbad
    with open(os.path.join(root, "campaign.json"), "w") as f:
        json.dump(manifest, f, indent=2, default=str)
    print("[done] %s  %d cells, %d failed" % (root, len(cells), nbad))
    os.close(rig_fd)
    return 0 if nbad == 0 else 3


if __name__ == "__main__":
    sys.exit(main())
