#!/usr/bin/env python3
"""ws_hierarchy runner: the three measured arms, one after another.

Design spec: doc/specs/2026-09-03-ws-hierarchy-ds.zh.md (S3 shapes, S4 order,
S5 gates, S9 dangerous actions).

  host_lat    bin/ws_lat_probe, one process per target, the 24-rung ladder
  host_bw     bin/bw_run --actor host --threads 32: --share-window up to
              64M, private per-thread slices (32 x ws) at 96M / 128M
  device_lat  bin/bw_run --actor device --serialize --hint shared, one port,
              the dualport F3 ladder (25 rungs on dram:1, 23 on dram:0)

The device BANDWIDTH arm is not run here: the figure reuses the frozen
dualport_rerun F3 data (ds S3.4).

Root only. The whole run is bracketed by MSR 0x1a4: every cpu's value is read
and recorded, 0x2f is written, and each cpu's OWN value is written back at the
end -- also on Ctrl-C. Refuses to start while another probe owns the rig.

Output: log/ws_hierarchy/<ts>/  (manifest.json, host_lat_dram_s{0,1}/,
host_bw.csv, device_lat.csv)
"""

import argparse
import json
import math
import os
import signal
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
BW_RUN = os.path.join(REPO, "bin", "bw_run")
WS_LAT = os.path.join(REPO, "bin", "ws_lat_probe")
BDF = "0000:bd:00.1"

KiB, MiB = 1024, 1024 * 1024

# the 24-rung host ladder (ws_residency's host arm; ds S4.1)
HOST_SIZES = ["4K", "8K", "16K", "32K", "48K", "64K", "128K", "192K", "256K",
              "384K", "512K", "1M", "2M", "3M", "4M", "8M", "16M", "32M",
              "48M", "64M", "96M", "128M", "256M", "512M"]
# host_bw: share up to the LLC, private slices beyond.  256M/512M private need
# an 8 / 16 GiB hugetlb pool per node (ds S4.1): the default pool (2848 x 2M =
# 5.5 GiB) holds 96M/128M only, and the G_POOL gate skips a rung the pool
# cannot hold.  Raise nr_hugepages to 8192 per node for those two rungs and
# put it back afterwards (2026-09-03 second run).
# the dualport F3 device ladder (25 rungs; dram:0 lacks 48K and 96K)
DEV_SIZES_S1 = [4 * KiB, 8 * KiB, 16 * KiB, 32 * KiB, 48 * KiB, 64 * KiB,
                96 * KiB, 128 * KiB, 192 * KiB, 256 * KiB, 384 * KiB, 512 * KiB,
                1 * MiB, 2 * MiB, 4 * MiB, 8 * MiB, 16 * MiB, 32 * MiB,
                64 * MiB, 96 * MiB, 128 * MiB, 192 * MiB, 256 * MiB,
                384 * MiB, 512 * MiB]
DEV_SIZES_S0 = [w for w in DEV_SIZES_S1 if w not in (48 * KiB, 96 * KiB)]

THREADS = 32
OP_SOCKET = 0
DURATION_MS = 3000
DEV_TARGET_OPS = 2_000_000
HP_BYTES = 2 * MiB
MSR_PREFETCH = 0x1A4
PREFETCH_OFF = 0x2F


def parse_size(s):
    s = s.strip()
    mult = {"K": KiB, "M": MiB, "G": 1024 * MiB}.get(s[-1].upper(), None)
    return int(s[:-1]) * mult if mult else int(s)


def fmt_size(b):
    for suf, m in (("G", 1024 * MiB), ("M", MiB), ("K", KiB)):
        if b % m == 0:
            return "%d%s" % (b // m, suf)
    return str(b)


HOST_BW_SHARE = [s for s in HOST_SIZES if parse_size(s) <= 64 * MiB]
HOST_BW_PRIVATE = ["96M", "128M", "256M", "512M"]

# --------------------------------------------------------------------------
# rig + machine state
# --------------------------------------------------------------------------

def rig_busy():
    out = subprocess.run(["ps", "-eo", "pid,comm,args"], capture_output=True,
                         text=True).stdout
    me = os.getpid()
    hits = []
    for line in out.splitlines()[1:]:
        parts = line.split(None, 2)
        if len(parts) < 3:
            continue
        pid, comm, args = parts
        if int(pid) == me:
            continue
        if comm.endswith("_probe") or comm in ("bw_run", "coh_runner") or \
           "bw_run" in args.split()[:1]:
            hits.append(line)
    return hits


def online_cpus():
    with open("/sys/devices/system/cpu/online") as f:
        s = f.read().strip()
    cpus = []
    for part in s.split(","):
        if "-" in part:
            a, b = part.split("-")
            cpus.extend(range(int(a), int(b) + 1))
        else:
            cpus.append(int(part))
    return cpus


def msr_read(cpu, reg):
    fd = os.open("/dev/cpu/%d/msr" % cpu, os.O_RDONLY)
    try:
        return int.from_bytes(os.pread(fd, 8, reg), "little")
    finally:
        os.close(fd)


def msr_write(cpu, reg, val):
    fd = os.open("/dev/cpu/%d/msr" % cpu, os.O_WRONLY)
    try:
        os.pwrite(fd, val.to_bytes(8, "little"), reg)
    finally:
        os.close(fd)


def unfreeze_uncore():
    for cpu in (0, 32):
        msr_write(cpu, 0x2FF0, 0)


def free_hugepages(node):
    p = "/sys/devices/system/node/node%d/hugepages/hugepages-2048kB/free_hugepages" % node
    with open(p) as f:
        return int(f.read().strip())


class PrefetchBracket:
    """Read every cpu's 0x1a4, write 0x2f, restore each cpu's OWN value."""

    def __init__(self):
        self.saved = {}

    def off(self):
        for cpu in online_cpus():
            self.saved[cpu] = msr_read(cpu, MSR_PREFETCH)
        for cpu in self.saved:
            msr_write(cpu, MSR_PREFETCH, PREFETCH_OFF)
        return {str(c): hex(v) for c, v in self.saved.items()}

    def restore(self):
        out = {}
        for cpu, v in self.saved.items():
            try:
                msr_write(cpu, MSR_PREFETCH, v)
                out[str(cpu)] = hex(v)
            except OSError as e:
                out[str(cpu)] = "FAILED %s" % e
        self.saved = {}
        return out


# --------------------------------------------------------------------------
# cells
# --------------------------------------------------------------------------

def run_cell(cmd, log, label):
    t0 = time.time()
    r = subprocess.run(cmd, capture_output=True, text=True)
    dt = time.time() - t0
    status = "ok" if r.returncode == 0 else "rc=%d" % r.returncode
    print("  %-48s %6.1fs  %s" % (label, dt, status), flush=True)
    if r.returncode != 0:
        print(r.stdout[-1500:], file=sys.stderr)
        print(r.stderr[-1500:], file=sys.stderr)
    log.append({"label": label, "argv": cmd, "rc": r.returncode,
                "seconds": round(dt, 1)})
    return r.returncode


def arm_host_lat(out_dir, reps, sizes, cells, dry):
    rc = 0
    for target in ("dram_s0", "dram_s1"):
        od = os.path.join(out_dir, "host_lat_%s" % target)
        cmd = [WS_LAT, "--target", target, "--reps", str(reps),
               "--ws-list", ",".join(sizes), "--out-dir", od]
        if dry:
            cmd.append("--dry-run")
        rc |= run_cell(cmd, cells, "host_lat %s x%d" % (target, reps))
    return rc


def arm_host_bw(out_dir, reps, sizes, cells, dry):
    csv = os.path.join(out_dir, "host_bw.csv")
    rc = 0
    share = [s for s in sizes if s in HOST_BW_SHARE]
    private = [s for s in sizes if s in HOST_BW_PRIVATE]
    for rep in range(1, reps + 1):
        for size in share + private:
            mode = "share" if size in share else "private"
            for target, tname in (("dram:0", "dram_s0"), ("dram:1", "dram_s1")):
                node = int(target[-1])
                case = "WSH.bw.s%d.%s.rd.t%d.%s" % (OP_SOCKET, tname, THREADS, mode)
                if mode == "share":
                    ws_alloc = size
                else:
                    need = THREADS * parse_size(size)
                    pages = need // HP_BYTES
                    if free_hugepages(node) < pages:
                        print("  %-48s SKIP gate=pool (need %d free 2M pages on node %d)"
                              % ("%s %s %s rep%d" % (case, size, mode, rep), pages, node))
                        cells.append({"label": "%s %s rep%d" % (case, size, rep),
                                      "rc": -1, "gate": "pool"})
                        continue
                    ws_alloc = fmt_size(need)
                cmd = [BW_RUN, "--actor", "host", "--dir", "rd",
                       "--target", target, "--op-socket", str(OP_SOCKET),
                       "--threads", str(THREADS),
                       "--ws-bytes", ws_alloc, "--window-bytes", ws_alloc,
                       "--duration-ms", str(DURATION_MS),
                       "--setup", "none", "--hp", "2M", "--imc",
                       "--case", case,
                       "--tag", "%s@%s" % (case, size),
                       "--notes", "note=wsh_bw;mode=%s;per_thread=%s;rep=%d"
                                  % (mode, size, rep),
                       "--csv", csv]
                if mode == "share":
                    cmd.insert(cmd.index("--setup"), "--share-window")
                if dry:
                    cmd.append("--dry-run")
                rc |= run_cell(cmd, cells, "host_bw %s %s %s rep%d" % (tname, size, mode, rep))
    return rc


def arm_device_lat(out_dir, reps, sizes_filter, cells, dry):
    csv = os.path.join(out_dir, "device_lat.csv")
    rc = 0
    if not dry:
        subprocess.run(["setpci", "-s", BDF, "COMMAND=0x006"], check=False)
    for rep in range(1, reps + 1):
        for ws in DEV_SIZES_S1:
            if sizes_filter and fmt_size(ws) not in sizes_filter:
                continue
            for target, tname, sizes in (("dram:1", "dram_s1", DEV_SIZES_S1),
                                         ("dram:0", "dram_s0", DEV_SIZES_S0)):
                if ws not in sizes:
                    continue
                lines = ws // 64
                loops = max(2, math.ceil(DEV_TARGET_OPS / lines))
                alloc = max(2 * MiB, ws)
                case = "WSH.lat.dev.%s.rd_shared.serial" % tname
                cmd = [BW_RUN, "--bdf", BDF, "--actor", "device", "--dir", "rd",
                       "--hint", "shared", "--target", target, "--setup", "cold",
                       "--ws-bytes", str(alloc), "--window-bytes", str(ws),
                       "--hp", "2M", "--loops", str(loops), "--ports", "1",
                       "--chain", "queued", "--serialize", "--imc",
                       "--case", case,
                       "--tag", "%s@%s" % (case, fmt_size(ws)),
                       "--notes", "note=wsh_lat;mode=serialize;rep=%d" % rep,
                       "--csv", csv]
                if dry:
                    cmd.append("--dry-run")
                rc |= run_cell(cmd, cells, "device_lat %s %s rep%d" % (tname, fmt_size(ws), rep))
    return rc


# --------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--arms", default="host_lat,host_bw,device_lat")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--sizes", default=None,
                    help="comma list restricting the host ladder / device ladder (smoke runs)")
    ap.add_argument("--out", default=None)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--force-rig", action="store_true",
                    help="skip the rig-busy refusal (debugging only)")
    a = ap.parse_args()

    arms = a.arms.split(",")
    for x in arms:
        if x not in ("host_lat", "host_bw", "device_lat"):
            sys.exit("bad arm %s" % x)
    sizes = HOST_SIZES if not a.sizes else a.sizes.split(",")

    if not a.dry_run and os.geteuid() != 0:
        sys.exit("needs root")
    busy = rig_busy()
    if busy and not a.force_rig:
        print("REFUSED: the rig is busy:\n  " + "\n  ".join(busy), file=sys.stderr)
        sys.exit(3)

    ts = time.strftime("%Y%m%d_%H%M%S")
    out_dir = a.out or os.path.join(REPO, "log", "ws_hierarchy", ts)
    os.makedirs(out_dir, exist_ok=True)
    sha = subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                         capture_output=True, text=True).stdout.strip()
    manifest = {
        "argv": sys.argv, "git_sha": sha, "start": ts, "arms": arms,
        "reps": a.reps, "sizes": sizes, "threads": THREADS,
        "op_socket": OP_SOCKET, "duration_ms": DURATION_MS,
        "device_target_ops": DEV_TARGET_OPS,
        "host_bw_share_sizes": [s for s in sizes if s in HOST_BW_SHARE],
        "host_bw_private_sizes": [s for s in sizes if s in HOST_BW_PRIVATE],
        "rig_check": busy, "dry_run": a.dry_run,
        "hugepages_free_before": {str(n): free_hugepages(n) for n in (0, 1)},
        "cells": [],
    }

    pf = PrefetchBracket()
    rc = 0

    def on_signal(signum, frame):
        raise KeyboardInterrupt()
    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)

    try:
        if not a.dry_run:
            manifest["msr_1a4_as_found"] = pf.off()
            unfreeze_uncore()
            manifest["unfroze_0x2ff0"] = True
        for arm in arms:
            print("== arm %s ==" % arm, flush=True)
            t0 = time.time()
            if arm == "host_lat":
                rc |= arm_host_lat(out_dir, a.reps, sizes, manifest["cells"], a.dry_run)
            elif arm == "host_bw":
                rc |= arm_host_bw(out_dir, a.reps, sizes, manifest["cells"], a.dry_run)
            else:
                rc |= arm_device_lat(out_dir, a.reps, a.sizes.split(",") if a.sizes else None,
                                     manifest["cells"], a.dry_run)
            manifest.setdefault("arm_seconds", {})[arm] = round(time.time() - t0, 1)
    except KeyboardInterrupt:
        manifest["interrupted"] = True
        rc = 130
    finally:
        if not a.dry_run:
            manifest["msr_1a4_restored"] = pf.restore()
        manifest["end"] = time.strftime("%Y%m%d_%H%M%S")
        with open(os.path.join(out_dir, "manifest.json"), "w") as f:
            json.dump(manifest, f, indent=2)
    bad = [c for c in manifest["cells"] if c["rc"] != 0]
    print("done: %d cells, %d failed/skipped, out=%s" % (len(manifest["cells"]), len(bad), out_dir))
    return 1 if (rc or bad) else 0


if __name__ == "__main__":
    sys.exit(main())
