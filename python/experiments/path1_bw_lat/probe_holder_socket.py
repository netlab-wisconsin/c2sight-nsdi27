#!/usr/bin/env python3
"""probe_holder_socket.py — why does a socket-0 host-cache source not survive
a device read, when the same source on socket 1 does?

THE OBSERVATION (log/path1_bw_lat/device_marks_20260820_0521)

    device -> node 1, 32 socket-1 cores holding 24 MiB dirty:
        imc_cas_rd/op = 0.034   imc_cas_wr/op = 0.000    the cores keep it
    device -> node 0, 32 socket-0 cores holding 24 MiB dirty:
        imc_cas_rd/op = 0.944   imc_cas_wr/op = 0.004    gone after ~one pass

0.004 write/op is 393216 writebacks over 64 M ops -- exactly one writeback per
line of the 24 MiB window.  So the placement WAS established and then destroyed
once, early, not eroded gradually and not never-placed.  The device is attached
to socket 1, so the failing case differs from the working one in TWO ways at
once and the run cannot say which matters:

    (a) the memory is HOMED on the far socket, or
    (b) the copy is CACHED on the far socket.

THE DISCRIMINATOR is to cross them.  A core can cache memory homed anywhere, so
all four combinations exist:

    mem node | holder socket | what it isolates
    ---------|---------------|------------------------------------------
       1     |      1        | the working baseline
       0     |      0        | the failing case
       0     |      1        | far HOME, near cache  -> if this HOLDS, the
                               home is innocent and (b) is the cause
       1     |      0        | near home, far CACHE  -> if this FAILS, (b)
                               is confirmed from the other side

Read imc_cas_rd/op: ~0 means the host cache really served the device, ~1 means
DRAM did.  imc_cas_wr/op ~ lines/ops means the placement was destroyed rather
than never made.

Everything else is held fixed at the device_marks settings: nc (RdCurr, so the
device never allocates and the host may keep the line), two AXI ports, a 24 MiB
window dirtied by 32 cores in contiguous slices, 64 M ops.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
BW_RUN = os.path.join(REPO, "bin", "bw_run")

MiB = 1024 * 1024
WINDOW = 24 * MiB
LINE = 64
TARGET_OPS = 64_000_000
SOCKET_CPUS = {0: list(range(0, 32)), 1: list(range(32, 64))}

# (mem node, holder socket, label)
COMBOS = [
    (1, 1, "near-home  near-cache   (baseline: works)"),
    (0, 0, "far-home   far-cache    (the failing case)"),
    (0, 1, "far-home   NEAR-cache   (home innocent?)"),
    (1, 0, "near-home  FAR-cache    (cache guilty?)"),
]


def loops_for(w):
    return max(2, min(65536, -(-TARGET_OPS // (w // LINE))))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    ts = time.strftime("%Y%m%d_%H%M")
    out_dir = args.out_dir or os.path.join(REPO, "log", "path1_bw_lat",
                                           "holder_socket_%s" % ts)
    csv_path = os.path.join(out_dir, "bw.csv")

    cells = []
    for node, hsock, label in COMBOS:
        cpus = ",".join(str(c) for c in SOCKET_CPUS[hsock])
        case = "HSOCK.mem%d.hold%d" % (node, hsock)
        cells.append((case, label, [
            BW_RUN, "--bdf", args.bdf,
            "--actor", "device", "--dir", "rd", "--hint", "nc",
            "--target", "dram:%d" % node,
            "--ws-bytes", str(WINDOW), "--window-bytes", str(WINDOW),
            "--hp", "2M", "--loops", str(loops_for(WINDOW)),
            "--setup", "host_dirty_split:32:%s" % cpus,
            "--chain", "queued", "--ports", "2", "--imc",
            "--case", case, "--csv", csv_path,
        ]))

    print("=== holder-socket discriminator ===")
    for case, label, _ in cells:
        print("  %-22s %s" % (case, label))
    if args.dry_run:
        print("\n[dry-run] " + " ".join(cells[0][2]))
        return 0
    if os.geteuid() != 0:
        raise SystemExit("REFUSED: needs root")
    ps = subprocess.run(["ps", "-eo", "comm="], capture_output=True, text=True).stdout
    if re.search(r"^(bw_run|host_bw_lat_pro|device_bw_lat_p|home_interf_pro|coh_runner)$",
                 ps, re.M):
        raise SystemExit("REFUSED: another probe is live (the FPGA is a singleton)")
    subprocess.run(["setpci", "-s", args.bdf, "COMMAND=0x006"], check=False)

    os.makedirs(os.path.join(out_dir, "raw"), exist_ok=True)
    for rep in range(1, args.reps + 1):
        for case, label, argv in cells:
            log = os.path.join(out_dir, "raw", "%s.r%d.log" % (case, rep))
            with open(log, "w") as lf:
                p = subprocess.run(argv, stdout=lf, stderr=subprocess.STDOUT,
                                   timeout=600)
            print("  rep%d %-22s rc=%d" % (rep, case, p.returncode))
    subprocess.run(["sync"])

    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if uid and gid:
        for root, dirs, files in os.walk(out_dir):
            for n in dirs + files:
                try:
                    os.chown(os.path.join(root, n), int(uid), int(gid))
                except OSError:
                    pass
        os.chown(out_dir, int(uid), int(gid))

    with open(os.path.join(out_dir, "manifest.json"), "w") as f:
        json.dump({"tool": "probe_holder_socket.py", "combos": COMBOS,
                   "window_bytes": WINDOW, "reps": args.reps,
                   "argv": sys.argv}, f, indent=2)
    print("\n=== done: %s ===" % out_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
