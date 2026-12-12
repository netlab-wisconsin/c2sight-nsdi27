#!/usr/bin/env python3
"""run_path1_saturation.py — path1 (cache-HIT) bandwidth saturation.

The twin of the path2 saturation family (`doc/writing/plots/_archive/path2/saturation/`,
data from `log/bw_hdm_coldsat_v1`).  Same figure shape -- x = concurrent host
threads, y = achieved read bandwidth -- and the same four host paths, but the
working set is CACHE-RESIDENT instead of 512 MiB and every cell is hot instead
of `--cold-pass`.  path2 answers "how fast does MEMORY serve this path".  This
one answers "how fast does CACHE serve it, and how many cores does that take".

    path2   --cold-pass, 512 MiB, every byte comes from DRAM/HDM
    path1   hot, cache-resident, every byte comes from L1 / L2 / LLC


The one design problem, and how this run answers it
---------------------------------------------------
`bw_run --threads N --ws-bytes W` cuts W into N consecutive equal slices, one
per thread (src/bandwidth/bw_host.c, bw_build_segs).  So the per-thread stripe
is W/N, and the CACHE LEVEL that serves the stream depends on that stripe:

    stripe < 48 KiB          the core's own L1d serves it
    48 KiB < stripe < 2 MiB  the core's own L2 serves it
    stripe > 2 MiB, and
    N x stripe < 60 MiB      the socket's LLC serves it

A run that fixes the TOTAL working set therefore slides down the hierarchy as
threads are added -- at 48 MiB it is an LLC measurement at 1 thread and an L2
measurement at 24 -- and its curve would mean a different thing at each end of
its own x axis.  That is not a saturation curve, it is three of them spliced.

So the stripe is what this run holds fixed, and the total grows with the thread
count.  One row per level, each with a ladder as long as that level can hold:

    l1          32 KiB/thread    threads 1..24   (fits 48 KiB L1d)
    l2           1 MiB/thread    threads 1..24   (past L1d, fits 2 MiB L2)
    llc          3 MiB/thread    threads 1..16   (past L2; 16 x 3 = 48 of 60 MiB)
    llc_fixws   48 MiB TOTAL     threads 1..24   the control described above:
                                 the stripe SHRINKS, so this row is expected to
                                 leave the LLC and converge on the l2 row.  If
                                 it does not, the level model above is wrong.

`llc` stops at 16 threads because 24 x 3 MiB = 72 MiB does not fit a 60 MiB
LLC.  That truncation is a property of the machine, not a choice, and it is
why `llc_fixws` is worth its 24 cells: between them the two rows bracket what
the LLC does at high thread counts.

Every cell carries the witness that says which level actually served it:
`--core-pmon --core-set levels` opens MEM_LOAD_RETIRED.L1_HIT / L2_HIT /
L3_HIT / L3_MISS on EVERY worker core (bw_pmon.c).  These are per-thread and
retirement-based, so unlike the socket-wide iMC CAS counter they cannot be
polluted by another tenant on the same socket -- which matters on this box,
where one was live during the first path1 runs.  The DRAM rows carry `--imc`
as well; a cache hit must show ~0 CAS/op there too, and the two witnesses
disagreeing is information.

Rows (identical to the path2 figure's four host paths):

    intraC    LS core -> LS DRAM              --op-socket 1 --target dram:1
    interC    LS core -> RS DRAM (UPI)        --op-socket 1 --target dram:0
    interD    LS core -> HDM (CXL)            --op-socket 1 --target hdm
    interCD   RS core -> HDM (UPI + CXL)      --op-socket 0 --target hdm

For a sustained cache hit the four are EXPECTED to overlap: a line resident in
this core's L1/L2 or this socket's LLC is never fetched from its home, so the
home distance cannot appear.  The overlap is the result.  A run in which they
separate means the stream is not staying resident, and the level witness will
say so before the bandwidth does.

Usage
-----
    sudo python3 python/experiments/path1_bw_lat/run_path1_saturation.py
    sudo python3 .../run_path1_saturation.py --levels l1,l2 --rows intraC --reps 1
    python3 .../run_path1_saturation.py --dry-run      # no root, prints the matrix

Output: log/path1_bw_lat/saturation_<ts>/{p1,p2,p3}/bw.csv + raw/<case>.log,
plus manifest.json at the top.  Analyse with analyze_saturation.py.
"""

import argparse
import json
import os
import signal
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "python", "lib"))
from prefetch_msr import PrefetchBracket          # noqa: E402

BIN = os.path.join(REPO, "bin", "bw_run")
DEFAULT_BDF = "0000:bd:00.1"

KiB = 1024
MiB = 1024 * 1024

# --- the machine, as measured (lscpu on this host, 2026-08-19) --------------
L1D_PER_CORE = 48 * KiB          # 3 MiB / 64 instances
L2_PER_CORE = 2 * MiB            # 128 MiB / 64 instances
LLC_PER_SOCKET = 60 * MiB        # 120 MiB / 2 instances
CORES_PER_SOCKET = 32

# --- rows: (label, --op-socket, --target, use --imc) ------------------------
# --imc is the DRAM location witness.  An HDM row sits behind CXL.mem, not
# behind this socket's memory controller, so its CAS counters would only show
# ambient -- same rule the coldsat family uses.
ROWS = [
    ("intraC",  1, "dram:1", True),
    ("interC",  1, "dram:0", True),
    ("interD",  1, "hdm",    False),
    ("interCD", 0, "hdm",    False),
]

# --- levels: (label, stripe bytes or None, fixed total or None, threads) ----
# Exactly one of stripe/total is set.  See the module docstring for the sizing
# argument; the assertions in check_levels() re-derive it at runtime so a later
# edit cannot quietly move a row into the wrong level.
LEVELS = [
    ("l1",        32 * KiB, None,     [1, 2, 4, 8, 16, 24]),
    ("l2",         1 * MiB, None,     [1, 2, 4, 8, 16, 24]),
    ("llc",        3 * MiB, None,     [1, 2, 4, 8, 16]),
    ("llc_fixws",  None,    48 * MiB, [1, 2, 4, 8, 16, 24]),
]

DEFAULT_DURATION_MS = 3000
DEFAULT_REPS = 3
CELL_TIMEOUT_S = 300


def check_levels():
    """Re-derive the sizing rule at runtime.

    The comment in LEVELS is an argument; this is the check.  It fires on a
    later edit that moves a row into a level it does not belong to -- the
    failure mode that would silently relabel the whole figure.
    """
    bad = []
    for label, stripe, total, threads in LEVELS:
        if (stripe is None) == (total is None):
            bad.append("%s: set exactly one of stripe/total" % label)
            continue
        for n in threads:
            if n > CORES_PER_SOCKET:
                bad.append("%s t%d: more threads than physical cores" % (label, n))
            s = stripe if stripe is not None else total // n
            ws = stripe * n if stripe is not None else total
            if label == "l1" and s >= L1D_PER_CORE:
                bad.append("%s t%d: stripe %d is not inside a %d B L1d"
                           % (label, n, s, L1D_PER_CORE))
            if label == "l2" and not (L1D_PER_CORE < s < L2_PER_CORE):
                bad.append("%s t%d: stripe %d is not between L1d and L2"
                           % (label, n, s))
            if label == "llc" and not (s > L2_PER_CORE and ws < LLC_PER_SOCKET):
                bad.append("%s t%d: stripe %d / total %d is not an LLC point"
                           % (label, n, s, ws))
            if label == "llc_fixws" and ws >= LLC_PER_SOCKET:
                bad.append("%s t%d: total %d does not fit the LLC" % (label, n, ws))
    if bad:
        raise SystemExit("REFUSED: level table is inconsistent:\n  "
                         + "\n  ".join(bad))


def hp_for(ws_bytes):
    """Hugepage size to ask for.

    Same rule as bw_sweep.hp_for(): bw_alloc rounds the request UP to the page
    size it uses, so a 2 MiB hugepage would turn a 768 KiB l1-row working set
    into a 2 MiB one and move it out of the level it is named for.
    """
    return "2M" if ws_bytes >= 2 * MiB else "4K"


def build_matrix(rows, levels, duration_ms):
    """One dict per cell.  Pure -- no hardware, so --dry-run prints the truth."""
    cells = []
    for row_label, sock, target, imc in rows:
        for lvl_label, stripe, total, threads in levels:
            for n in threads:
                ws = stripe * n if stripe is not None else total
                cells.append({
                    "case": "P1SAT.%s.%s.rd.t%d" % (row_label, lvl_label, n),
                    "row": row_label,
                    "level": lvl_label,
                    "threads": n,
                    "op_socket": sock,
                    "target": target,
                    "ws_bytes": ws,
                    "stripe_bytes": ws // n,
                    "hp": hp_for(ws),
                    "imc": imc,
                    "duration_ms": duration_ms,
                })
    return cells


def cell_argv(cell, csv_path, bdf):
    argv = [
        BIN,
        "--bdf", bdf,
        "--actor", "host",
        "--dir", "rd",
        "--target", cell["target"],
        "--op-socket", str(cell["op_socket"]),
        "--setup", "none",
        "--ws-bytes", str(cell["ws_bytes"]),
        "--hp", cell["hp"],
        "--threads", str(cell["threads"]),
        "--duration-ms", str(cell["duration_ms"]),
        # The defining witness: which level served the loads, per worker core.
        "--core-pmon", "--core-set", "levels",
        "--case", cell["case"],
        "--tag", "%s@%dK/thr" % (cell["case"], cell["stripe_bytes"] // KiB),
        "--csv", csv_path,
    ]
    if cell["imc"]:
        argv.append("--imc")
    return argv


def gate_no_other_probe():
    """The FPGA is a singleton (CLAUDE.md).  Two probes wedge it past software
    recovery, and the HDM rows here do touch the BAR."""
    try:
        out = subprocess.run(["ps", "-eo", "pid,comm,args"],
                             capture_output=True, text=True, timeout=20).stdout
    except Exception:
        return
    hits = []
    for line in out.splitlines()[1:]:
        if any(k in line for k in ("bw_run", "_probe", "coh_runner", "tgen_test")):
            if "run_path1_saturation" in line or "grep" in line:
                continue
            hits.append(line.strip())
    if hits:
        raise SystemExit("REFUSED: another probe is live -- the FPGA is a "
                         "singleton and two drivers wedge it:\n  "
                         + "\n  ".join(hits[:5]))


def gate_ras():
    """DIMMA1 / device-bias history: rasdaemon is the first thing to check."""
    try:
        r = subprocess.run(["ras-mc-ctl", "--errors"],
                           capture_output=True, text=True, timeout=30)
    except Exception:
        print("[warn] ras-mc-ctl not available -- memory errors are invisible")
        return None
    txt = (r.stdout or "") + (r.stderr or "")
    for line in txt.splitlines():
        low = line.lower()
        if "error" in low and "no " not in low:
            print("[warn] rasdaemon: %s" % line.strip())
    return txt


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--bdf", default=DEFAULT_BDF)
    ap.add_argument("--reps", type=int, default=DEFAULT_REPS,
                    help="whole-matrix passes (default %d); a pass is the unit "
                         "so drift shows up as a pass difference, not as a "
                         "per-cell artifact" % DEFAULT_REPS)
    ap.add_argument("--duration-ms", type=int, default=DEFAULT_DURATION_MS)
    ap.add_argument("--rows", default=None,
                    help="comma list of %s" % ",".join(r[0] for r in ROWS))
    ap.add_argument("--levels", default=None,
                    help="comma list of %s" % ",".join(l[0] for l in LEVELS))
    ap.add_argument("--prefetch", choices=("off", "on"), default="off",
                    help="off (default) disables the HW prefetchers for the "
                         "whole campaign and restores the AS-FOUND 0x1a4 on "
                         "every exit path; on takes the run with them as found")
    ap.add_argument("--repair-1a4", default=None, metavar="HEX",
                    help="write this value to MSR 0x1a4 on every cpu BEFORE "
                         "reading the as-found state, and make it the value "
                         "the bracket restores.  Use it when the split-0x1a4 "
                         "gate fires: a probe that died without running its "
                         "restore leaves its cores at 0x2f, and the repair is "
                         "what the per-core atexit hook could not do.  This "
                         "host's documented baseline is 0x20.")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the matrix and the first command; touch nothing")
    args = ap.parse_args()

    check_levels()

    rows = ROWS
    if args.rows:
        want = [s.strip() for s in args.rows.split(",") if s.strip()]
        rows = [r for r in ROWS if r[0] in want]
        missing = set(want) - {r[0] for r in rows}
        if missing:
            raise SystemExit("unknown row(s): %s" % ",".join(sorted(missing)))
    levels = LEVELS
    if args.levels:
        want = [s.strip() for s in args.levels.split(",") if s.strip()]
        levels = [l for l in LEVELS if l[0] in want]
        missing = set(want) - {l[0] for l in levels}
        if missing:
            raise SystemExit("unknown level(s): %s" % ",".join(sorted(missing)))
    if not rows or not levels:
        raise SystemExit("nothing to run")

    cells = build_matrix(rows, levels, args.duration_ms)

    ts = time.strftime("%Y%m%d_%H%M")
    out_dir = args.out_dir or os.path.join(REPO, "log", "path1_bw_lat",
                                           "saturation_%s" % ts)

    print("=== path1 saturation ===")
    print("  rows    : %s" % ",".join(r[0] for r in rows))
    print("  levels  : %s" % ",".join(l[0] for l in levels))
    print("  cells   : %d per pass x %d passes = %d"
          % (len(cells), args.reps, len(cells) * args.reps))
    print("  est time: ~%.0f min (at %.1f s/cell)"
          % (len(cells) * args.reps * (args.duration_ms / 1000.0 + 4.0) / 60.0,
             args.duration_ms / 1000.0 + 4.0))
    print("  out-dir : %s" % out_dir)
    for lvl_label, stripe, total, threads in levels:
        for n in threads:
            ws = stripe * n if stripe is not None else total
            print("    %-10s t%-3d stripe=%7.1f KiB  ws=%7.1f MiB  hp=%s"
                  % (lvl_label, n, (ws // n) / 1024.0, ws / 1048576.0,
                     hp_for(ws)))
        print()

    if args.dry_run:
        print("[dry-run] first command:")
        print("  " + " ".join(cell_argv(cells[0], "<csv>", args.bdf)))
        return 0

    if os.geteuid() != 0:
        raise SystemExit("REFUSED: needs root (MMIO via sysfs resourceN, "
                         "/proc/self/pagemap, mlock, /dev/cpu/*/msr).")
    if not os.path.exists(BIN):
        raise SystemExit("REFUSED: %s not built -- run `make bw_run`" % BIN)

    gate_no_other_probe()
    ras = gate_ras()

    os.makedirs(out_dir, exist_ok=True)

    pf = PrefetchBracket()
    repaired = None
    if args.repair_1a4 is not None:
        want = int(args.repair_1a4, 0)
        pf.read_all()                      # opens the fds
        before = dict(pf.saved)
        for cpu, fd in pf.fds.items():
            os.pwrite(fd, want.to_bytes(8, "little"), 0x1A4)
            pf.saved[cpu] = want
        repaired = {"to": "0x%x" % want,
                    "cpus_changed": sorted(c for c, v in before.items()
                                           if v != want),
                    "values_before": sorted({"0x%x" % v for v in before.values()})}
        print("[msr] repaired 0x1a4 -> 0x%x on %d cpu(s) (was %s)"
              % (want, len(repaired["cpus_changed"]),
                 ",".join(repaired["values_before"])))
    else:
        pf.read_all()

    # A SPLIT 0x1a4 invalidates a bandwidth run before it starts: some cores
    # prefetch and some do not, so the per-thread rate depends on WHICH core a
    # worker landed on, and the thread axis stops meaning thread count.  The
    # usual cause is a probe that died before its per-core atexit restore ran,
    # which leaves exactly that probe's cpu list at 0x2f.  Refuse and name them.
    distinct = sorted(set(pf.saved.values()))
    if len(distinct) > 1:
        by_val = {}
        for cpu, v in pf.saved.items():
            by_val.setdefault(v, []).append(cpu)
        lines = ["  0x%x on %d cpu(s): %s" % (v, len(by_val[v]),
                                              sorted(by_val[v])[:24])
                 for v in distinct]
        raise SystemExit(
            "REFUSED: MSR 0x1a4 is not uniform across the machine --\n"
            + "\n".join(lines)
            + "\n  A run taken on a split machine cannot be compared with "
              "anything.\n  This host's baseline is 0x20; repair with "
              "--repair-1a4 0x20 after checking that no live probe owns "
              "those cores (`ps aux | grep -E 'probe|bw_run|tgen'`).")

    manifest = {
        "tool": "python/experiments/path1_bw_lat/run_path1_saturation.py",
        "started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "git_sha": subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                                  capture_output=True, text=True).stdout.strip(),
        "argv": sys.argv,
        "bdf": args.bdf,
        "out_dir": out_dir,
        "reps": args.reps,
        "duration_ms": args.duration_ms,
        "prefetch": args.prefetch,
        "msr_1a4_before_run": pf.summary(),
        "msr_1a4_repair": repaired,
        "machine": {
            "l1d_per_core": L1D_PER_CORE,
            "l2_per_core": L2_PER_CORE,
            "llc_per_socket": LLC_PER_SOCKET,
            "cores_per_socket": CORES_PER_SOCKET,
        },
        "rows": [{"label": r[0], "op_socket": r[1], "target": r[2], "imc": r[3]}
                 for r in rows],
        "levels": [{"label": l[0], "stripe_bytes": l[1], "total_bytes": l[2],
                    "threads": l[3]} for l in levels],
        "witness": "--core-pmon --core-set levels (MEM_LOAD_RETIRED "
                   "L1_HIT/L2_HIT/L3_HIT/L3_MISS, per worker core)",
        "ras_mc_ctl_before": (ras or "").strip()[:4000],
        "cells": [],
    }

    def write_manifest():
        with open(os.path.join(out_dir, "manifest.json"), "w") as f:
            json.dump(manifest, f, indent=2)

    def bail(signum, _frame):
        manifest["interrupted_by_signal"] = signum
        raise KeyboardInterrupt

    signal.signal(signal.SIGINT, bail)
    signal.signal(signal.SIGTERM, bail)

    rc = 0
    try:
        if args.prefetch == "off":
            pf.arm()
            print("[msr] 0x1a4 armed to 0x2f on every online cpu "
                  "(as found: %s)" % pf.summary())

        for rep in range(1, args.reps + 1):
            pdir = os.path.join(out_dir, "p%d" % rep)
            raw = os.path.join(pdir, "raw")
            os.makedirs(raw, exist_ok=True)
            csv_path = os.path.join(pdir, "bw.csv")
            print("\n=== pass %d/%d -> %s ===" % (rep, args.reps, pdir))

            for i, cell in enumerate(cells, 1):
                argv = cell_argv(cell, csv_path, args.bdf)
                log = os.path.join(raw, "%s.log" % cell["case"])
                t0 = time.time()
                pf.dirty = True        # a probe of ours is now live
                with open(log, "w") as lf:
                    try:
                        p = subprocess.run(argv, stdout=lf,
                                           stderr=subprocess.STDOUT,
                                           timeout=CELL_TIMEOUT_S)
                        cell_rc, timed_out = p.returncode, False
                    except subprocess.TimeoutExpired:
                        cell_rc, timed_out = -1, True
                el = time.time() - t0
                manifest["cells"].append({
                    "pass": rep, "index": i, "case": cell["case"],
                    "row": cell["row"], "level": cell["level"],
                    "threads": cell["threads"], "ws_bytes": cell["ws_bytes"],
                    "stripe_bytes": cell["stripe_bytes"], "hp": cell["hp"],
                    "rc": cell_rc, "timed_out": timed_out,
                    "elapsed_s": round(el, 3), "log": log,
                })
                flag = "ok " if cell_rc == 0 else "FAIL"
                print("  [%3d/%3d] %s %-34s %5.1fs%s"
                      % (i, len(cells), flag, cell["case"], el,
                         "" if cell_rc == 0 else "  rc=%d" % cell_rc))
                if cell_rc != 0:
                    rc = 1
                write_manifest()

            # A hard reset eats the last ~30 s of page cache (CLAUDE.md).
            subprocess.run(["sync"])
    except KeyboardInterrupt:
        print("\n[abort] interrupted -- restoring 0x1a4 and writing the manifest")
        rc = 130
    finally:
        pf.restore()
        bad = pf.verify()
        manifest["msr_1a4_restore_mismatch"] = bad
        manifest["finished_utc"] = time.strftime("%Y-%m-%dT%H:%M:%SZ",
                                                 time.gmtime())
        write_manifest()
        subprocess.run(["sync"])
        if bad:
            print("[ERROR] 0x1a4 not restored on %d cpu(s): %s"
                  % (len(bad), sorted(bad)[:8]))
            rc = rc or 1
        else:
            print("[msr] 0x1a4 restored to the as-found value on every cpu")

    # Hand the tree back to the invoking user: the run needs root, the
    # analysis does not, and a root-owned run dir means every analyze pass
    # has to be told to write somewhere else.
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if uid and gid:
        for root, dirs, files in os.walk(out_dir):
            for name in dirs + files:
                try:
                    os.chown(os.path.join(root, name), int(uid), int(gid))
                except OSError:
                    pass
        try:
            os.chown(out_dir, int(uid), int(gid))
        except OSError:
            pass

    print("\n=== done: %s (rc=%d) ===" % (out_dir, rc))
    print("next: python3 python/experiments/path1_bw_lat/analyze_saturation.py %s"
          % out_dir)
    return rc


if __name__ == "__main__":
    sys.exit(main())
