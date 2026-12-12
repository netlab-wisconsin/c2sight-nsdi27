#!/usr/bin/env python3
"""flush_walk_sweep - drive bin/flush_walk_probe over the bulk-flush ladders.

File:        python/experiments/device_flush/flush_walk_sweep.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Goal-1 / device_flush P2 (doc/closed_issues/device_flush_test_plan.md §5).
    The IP has three flush operations; only the single-line one (`--op F`) has
    ever been measured.  This driver runs the two NEVER-MEASURED bulk flushes:

      FH = Flush Entire DCOH Host Cache   (awuser 0x5) - walks the 256 KiB /
           4096-line host-memory partition
      FD = Flush Entire DCOH Device Cache (awuser 0x6) - walks the 64 KiB /
           1024-line direct-mapped HDM cache

    One child process per ROW, where a row is one (home, op) pair.  The child
    owns the whole ladder for that row: it seeds N lines in one device state,
    issues the TIMED bulk flush, then immediately issues a SECOND one whose
    latency is the empty-walk floor for free.  This script only builds argv,
    streams the child, concatenates every row's result.csv into one merged CSV,
    and renders the figures.

    Why the row set has five entries and not three.  Per IP UG p18-19 the two
    bulk flushes touch DISJOINT cache partitions, so two of the rows are
    CROSS-PARTITION NEGATIVE CONTROLS:

      s1,FH   s0,FH   hdm,FD      the three real ladders
      hdm,FH                      HDM$ lines resident, host-cache flush issued
      s1,FD                       host-cache lines resident, HDM$ flush issued

    Both controls must land exactly on the empty walk.  If either one rises
    with N, the partition contract is broken and every FH/FD slope in the run
    is suspect - stop and read the CLST trace before believing anything else.

    Safety.  There is ONE TGEN task FSM on this box and two drivers of it cost
    a power cycle, so this script runs the rows strictly
    one at a time and ABORTS on the first non-zero child rc rather than keep
    driving a possibly-wedged generator.  HDM-homed rows put device requests at
    HDM PAs, which needs target_hdm - misdriving that bit wedges the DCOH MSHR
    until a power cycle (trap 3) - so they are gated behind --allow-device-hdm,
    the outer of two gates (the probe refuses a second time on its own).

    All output goes under log/, never result/ (repo rule).

Usage:
    sudo python3 python/experiments/device_flush/flush_walk_sweep.py \
        [--bdf BDF] [--out-dir log] [--reps 16] [--imc] [--allow-device-hdm] \
        [--rows s1:FH,s0:FH] [--occ-lines 0,1,64,256] [--dry-run]
    python3 python/experiments/device_flush/flush_walk_sweep.py --selftest
"""
from __future__ import annotations

import argparse
import csv
import datetime
import json
import os
import re
import select
import shlex
import subprocess
import sys
import tempfile
import time

# The device-exclusivity preflight lives in the bandwidth sweeper because that is
# where it was first paid for. Import it rather than growing a second process
# scan that could drift out of step with it.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "bandwidth"))
from bw_sweep import preflight_exclusive          # noqa: E402

MiB = 1024 * 1024

DEFAULT_BDF = "0000:bd:00.1"
DEFAULT_TIMEOUT_S = 900
PROBE = "flush_walk_probe"
PLOT_SCRIPT = "plot_flush_walk.py"

# ---------------------------------------------------------------------------
# The CSV contract with bin/flush_walk_probe.  Do not reorder: the plotter and
# every committed CSV read these names positionally-by-name.
# ---------------------------------------------------------------------------

RESULT_COLUMNS = [
    "case", "home", "start_state", "op", "occ_lines", "occ_bytes", "page",
    "reps", "samples", "median_ns", "p25_ns", "p75_ns", "min_ns", "max_ns",
    "empty_median_ns", "net_ns", "ns_per_line",
    "cas_rd_s0", "cas_wr_s0", "cas_rd_s1", "cas_wr_s1", "rc",
]

SAMPLE_COLUMNS = [
    "case", "home", "start_state", "op", "occ_lines", "rep", "phase",
    "cycles", "latency_ns",
]

# ---------------------------------------------------------------------------
# Rows and ladders
# ---------------------------------------------------------------------------

# home tokens are MACHINE space (s0/s1/hdm -> S0/S1/HDM); RS/LS are display
# only and never appear on a CLI flag or in a CSV column.
HOMES = ("S0", "S1", "HDM")
OPS = ("FH", "FD")

DEFAULT_ROWS = "s1:FH,s0:FH,hdm:FD,hdm:FH,s1:FD"

# Which cache partition each op walks, and which homes live in it (IP UG p18-19).
OP_PARTITION = {"FH": "host_cache", "FD": "hdm_cache"}
HOME_PARTITION = {"S0": "host_cache", "S1": "host_cache", "HDM": "hdm_cache"}

# Occupancy ladders, chosen by where the SEEDED lines live - that is what caps
# the resident set.  Host-memory cache = 4096 lines (256 KiB, 4-way);
# HDM$ = 1024 lines (64 KiB, direct-mapped), above which occ is unreachable
# (test plan §7 blind spot 7).
LADDER_HOST = [0, 1, 64, 256, 1024, 2048, 4096]
LADDER_HDM = [0, 1, 64, 256, 512, 1024]

# The walked window.  Never size a device working set by shrinking the
# allocation: the window is the axis, the allocation stays >= 2 MiB
# so the pages are real 2 MiB hugepages and the PA stays contiguous.
DEFAULT_WINDOW_BYTES = 2 * MiB
DEFAULT_PAGE = "2M"
DEFAULT_STATES = "I,S,E,M"      # I = seed nothing = the empty-walk floor


def default_ladder(home: str) -> list[int]:
    """Occupancy ladder for a row, decided by the seeded lines' home."""
    return list(LADDER_HDM if home == "HDM" else LADDER_HOST)


def is_cross_partition(home: str, op: str) -> bool:
    """True when the row seeds one partition and flushes the other one."""
    return HOME_PARTITION[home] != OP_PARTITION[op]


def parse_rows(spec: str) -> list[tuple[str, str]]:
    """Parse a --rows string into canonical [(HOME, OP), ...].

    Accepts both the paired form `s1:FH,hdm:FD` (also `/` or `.` as the
    separator) and the flat form `s1,FH,hdm,FD`, because a row itself contains
    a comma in the plan's notation.  Order is preserved and duplicates are
    dropped (the FSM is a singleton; running a row twice buys nothing)."""
    tokens = [t for t in re.split(r"[,\s]+", (spec or "").strip()) if t]
    if not tokens:
        raise ValueError("--rows is empty")
    rows: list[tuple[str, str]] = []
    pending: str | None = None
    for tok in tokens:
        parts = [p for p in re.split(r"[:/.]", tok) if p]
        if len(parts) == 2:
            if pending is not None:
                raise ValueError("dangling row token %r before %r" % (pending, tok))
            rows.append(_norm_row(parts[0], parts[1]))
        elif len(parts) == 1:
            if pending is None:
                pending = parts[0]
            else:
                rows.append(_norm_row(pending, parts[0]))
                pending = None
        else:
            raise ValueError("cannot parse row token %r (want home:op)" % tok)
    if pending is not None:
        raise ValueError("dangling row token %r (want home:op)" % pending)
    out: list[tuple[str, str]] = []
    for r in rows:
        if r not in out:
            out.append(r)
    return out


def _norm_row(home: str, op: str) -> tuple[str, str]:
    h, o = home.strip().upper(), op.strip().upper()
    if h not in HOMES:
        raise ValueError("unknown home %r (want one of %s)"
                         % (home, "/".join(h.lower() for h in HOMES)))
    if o not in OPS:
        raise ValueError("unknown bulk-flush op %r (want FH or FD; the "
                         "single-line op F is measured by "
                         "bin/cacheline_state_latency, not this probe)" % op)
    return (h, o)


def row_dir_name(home: str, op: str) -> str:
    return "%s_%s" % (home.lower(), op)


def gate_hdm_rows(rows, allow_device_hdm: bool):
    """Drop HDM-homed rows unless the operator explicitly opted in.

    Not a convenience filter: seeding HDM lines means device requests at HDM
    PAs, which need target_hdm=1, and getting that bit wrong wedges the DCOH
    MSHR until the machine is power-cycled (CLAUDE.md gotchas)."""
    if allow_device_hdm:
        return list(rows)
    dropped = [r for r in rows if r[0] == "HDM"]
    if dropped:
        print("[flush_walk] skipping %d HDM row(s) - pass --allow-device-hdm "
              "(operator present) to include them:\n"
              "             %s"
              % (len(dropped), ", ".join("%s,%s" % (h.lower(), o)
                                         for h, o in dropped)), flush=True)
    return [r for r in rows if r[0] != "HDM"]


# ---------------------------------------------------------------------------
# Child argv
# ---------------------------------------------------------------------------

def child_argv(args, home: str, op: str, out_dir: str, occ: list[int]) -> list[str]:
    """argv for one row's bin/flush_walk_probe process."""
    cmd = ["sudo", os.path.join(args.bin_dir, PROBE),
           "--bdf", args.bdf,
           "--home", home,
           "--op", op,
           "--states", args.states,
           "--occ-lines", ",".join(str(n) for n in occ),
           "--reps", str(args.reps),
           "--window-bytes", str(args.window_bytes),
           "--page", args.page,
           "--out-dir", out_dir]
    if args.hdm_node >= 0:
        cmd += ["--hdm-node", str(args.hdm_node)]
    if args.imc:
        cmd.append("--imc")
    # The inner half of the two-gate HDM rule; only an HDM-homed row seeds at
    # HDM PAs, so only that row carries the flag.
    if home == "HDM" and args.allow_device_hdm:
        cmd.append("--allow-device-hdm")
    return cmd


# ---------------------------------------------------------------------------
# Process plumbing
# ---------------------------------------------------------------------------

def enable_bar(bdf: str) -> None:
    """Set PCIe COMMAND = Memory-Space + Bus-Master (0x006). MMIO/DMA to the
    FPGA BAR silently fail until this is set, and a PCIe reset / remove+rescan
    clears it back to 0 - so the sweep owns it. Without it every device cell
    fails rc=1 at its sanity check. Best-effort; never crash the sweep."""
    try:
        r = subprocess.run(["sudo", "setpci", "-s", bdf, "COMMAND=0x006"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                           text=True, timeout=15)
        cur = subprocess.run(["sudo", "setpci", "-s", bdf, "COMMAND"],
                             stdout=subprocess.PIPE, text=True,
                             timeout=15).stdout.strip()
        print("    BAR: PCIe COMMAND -> 0x%s (MSE+BME)%s"
              % (cur, "" if r.returncode == 0 else " (setpci warned)"), flush=True)
    except Exception as e:
        print("    BAR: enable failed: %s (device rows will fail)" % e, flush=True)


def stream_child(cmd: list[str], log_path: str, timeout: float) -> int:
    """Run one child, tee its stdout+stderr to `log_path` AND to our stdout.

    Returns the child rc, or -1 on timeout (the child is killed first). A
    timeout here means the generator may be wedged, so the caller must stop."""
    os.makedirs(os.path.dirname(os.path.abspath(log_path)), exist_ok=True)
    start = time.monotonic()
    timed_out = False
    with open(log_path, "wb") as lf:
        lf.write(("$ %s\n" % " ".join(shlex.quote(c) for c in cmd)).encode())
        lf.flush()
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, bufsize=0)
        try:
            while True:
                remaining = timeout - (time.monotonic() - start)
                if remaining <= 0:
                    timed_out = True
                    break
                r, _, _ = select.select([p.stdout], [], [], min(remaining, 1.0))
                if r:
                    line = p.stdout.readline()
                    if not line:
                        break                       # EOF
                    lf.write(line)
                    lf.flush()
                    sys.stdout.write("      " + line.decode("utf-8", "replace"))
                    sys.stdout.flush()
                elif p.poll() is not None:
                    for line in p.stdout:           # drain
                        lf.write(line)
                        sys.stdout.write("      " + line.decode("utf-8", "replace"))
                    sys.stdout.flush()
                    break
        finally:
            if timed_out:
                p.kill()
                try:
                    p.wait(timeout=5)
                except Exception:
                    pass
        if timed_out:
            lf.write(b"\n(timed out after %d s)\n" % int(timeout))
            return -1
        return p.wait()


def abort(row, rc, args, run_dir) -> None:
    """Stop the sweep on a failed row. Never keep driving the generator."""
    home, op = row
    print("\n[flush_walk] ABORT: row %s,%s returned rc=%s"
          % (home.lower(), op, rc), flush=True)
    print("[flush_walk] The traffic generator may be wedged. Do NOT start "
          "another\n"
          "             run against it. Check health first:\n"
          "                 sudo python3 scripts/dev_ready.py --bdf %s\n"
          "             then recover with:\n"
          "                 sudo %s %s --reset-only\n"
          "                 sudo setpci -s %s COMMAND=0x006\n"
          "             If DEVICE_READY stays 0 through the whole ladder, the "
          "box needs a power cycle."
          % (args.bdf, os.path.join(args.bin_dir, "tgen_test"), args.bdf,
             args.bdf), flush=True)
    print("[flush_walk] partial data kept at %s" % run_dir, flush=True)


# ---------------------------------------------------------------------------
# CSV merge
# ---------------------------------------------------------------------------

def merge_csv(sources: list[str], out_path: str, columns: list[str]) -> int:
    """Concatenate every existing `sources` CSV into one, on `columns`.

    A missing source is skipped with a note (a row may have produced no raw
    file). A header that does not match the contract is reported loudly but
    still merged, field by name, so a schema drift is visible in the run log
    instead of silently reshaping the merged CSV."""
    n = 0
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=columns, extrasaction="ignore")
        w.writeheader()
        for src in sources:
            if not os.path.isfile(src):
                print("    merge: missing %s (skipped)" % src, flush=True)
                continue
            with open(src, newline="") as sf:
                rd = csv.DictReader(sf)
                got = list(rd.fieldnames or [])
                if got != columns:
                    print("    merge: WARNING %s header differs from the "
                          "contract\n              extra=%s missing=%s"
                          % (src, [c for c in got if c not in columns],
                             [c for c in columns if c not in got]), flush=True)
                for row in rd:
                    w.writerow({c: row.get(c, "") for c in columns})
                    n += 1
    return n


def summarize(result_csv: str) -> None:
    """One compact line per cell, so a failed cell is visible without grep."""
    if not os.path.isfile(result_csv):
        return
    with open(result_csv, newline="") as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        return
    print("\n%-30s %8s %10s %10s %10s %4s"
          % ("case", "occ", "median_ns", "empty_ns", "ns/line", "rc"))
    for r in rows:
        print("%-30s %8s %10s %10s %10s %4s"
              % (r.get("case", "?"), r.get("occ_lines", ""),
                 r.get("median_ns", ""), r.get("empty_median_ns", ""),
                 r.get("ns_per_line", "") or "-", r.get("rc", "")))
    bad = [r for r in rows if (r.get("rc") or "0").strip() not in ("0", "")]
    if bad:
        print("[flush_walk] %d cell(s) reported rc != 0" % len(bad), flush=True)


# ---------------------------------------------------------------------------
# Post-run: ownership + plots
# ---------------------------------------------------------------------------

def chown_to_sudo_user(path: str) -> None:
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if not (uid and gid):
        return
    for root, dirs, files in os.walk(path):
        for n in dirs + files:
            try:
                os.chown(os.path.join(root, n), int(uid), int(gid))
            except OSError:
                pass
    try:
        os.chown(path, int(uid), int(gid))
    except OSError:
        pass


def run_plots(run_dir: str) -> None:
    """Render the figures. Best-effort: a plot failure must never fail a sweep
    that already has its data on disk. matplotlib here is a `pip3 install
    --user` install invisible to root, so under sudo the plotter is dropped to
    the invoking user - which also means it needs to OWN run_dir first."""
    here = os.path.dirname(os.path.abspath(__file__))
    script = os.path.join(here, PLOT_SCRIPT)
    if not os.path.isfile(script):
        print("  WARN: plot script not found: %s" % script, flush=True)
        return
    sudo_user = os.environ.get("SUDO_USER")
    if sudo_user and os.geteuid() == 0:
        chown_to_sudo_user(run_dir)
    cmd = [sys.executable, script, run_dir]
    if sudo_user and os.geteuid() == 0:
        cmd = ["sudo", "-H", "-u", sudo_user] + cmd
    print("rendering plots ...", flush=True)
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, timeout=600)
    except Exception as e:
        print("  WARN: could not launch %s: %s" % (PLOT_SCRIPT, e), flush=True)
        return
    for line in (r.stdout or "").strip().splitlines():
        print("  " + line, flush=True)
    if r.returncode != 0:
        print("  WARN: %s rc=%d (is numpy/matplotlib installed for %s?)"
              % (PLOT_SCRIPT, r.returncode, sudo_user or "this user"), flush=True)


def git_sha() -> str:
    try:
        return subprocess.run(["git", "rev-parse", "HEAD"], text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                              timeout=10).stdout.strip()
    except Exception:
        return ""


# ---------------------------------------------------------------------------
# Sweep
# ---------------------------------------------------------------------------

def sweep(args) -> int:
    try:
        rows = parse_rows(args.rows)
    except ValueError as e:
        print("[flush_walk] ERROR: %s" % e, file=sys.stderr)
        return 2
    rows = gate_hdm_rows(rows, args.allow_device_hdm)
    if not rows:
        print("[flush_walk] no rows left to run", file=sys.stderr)
        return 2

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    run_dir = os.path.abspath(os.path.join(args.out_dir,
                                           "device_flush_walk_%s" % stamp))
    raw_root = os.path.join(run_dir, "raw")
    os.makedirs(raw_root, exist_ok=True)

    occ_override = None
    if args.occ_lines:
        occ_override = [int(t) for t in re.split(r"[,\s]+", args.occ_lines.strip()) if t]

    plan = []
    for home, op in rows:
        occ = occ_override if occ_override is not None else default_ladder(home)
        plan.append((home, op, occ))

    print("[flush_walk] run dir : %s" % run_dir)
    print("[flush_walk] rows    : %d" % len(plan))
    for home, op, occ in plan:
        kind = ("CROSS-PARTITION CONTROL (must equal the empty walk)"
                if is_cross_partition(home, op) else "ladder")
        print("             %-8s op=%-2s  N=%s  %s"
              % (home.lower(), op, ",".join(str(n) for n in occ), kind))

    meta = {
        "tool": "flush_walk_sweep.py",
        "git_sha": git_sha(),
        "started": stamp,
        "argv": sys.argv,
        "resolved": {
            "bdf": args.bdf, "bin_dir": args.bin_dir, "out_dir": args.out_dir,
            "reps": args.reps, "states": args.states,
            "window_bytes": args.window_bytes, "page": args.page,
            "hdm_node": args.hdm_node, "imc": bool(args.imc),
            "allow_device_hdm": bool(args.allow_device_hdm),
            "timeout_s": args.timeout,
            "rows": ["%s,%s" % (h, o) for h, o, _ in plan],
            "occ_lines": {"%s,%s" % (h, o): occ for h, o, occ in plan},
        },
    }
    with open(os.path.join(run_dir, "run_meta.json"), "w") as fh:
        json.dump(meta, fh, indent=2)

    if args.dry_run:
        for home, op, occ in plan:
            out_dir = os.path.join(raw_root, row_dir_name(home, op))
            print("  " + " ".join(shlex.quote(c)
                                  for c in child_argv(args, home, op, out_dir, occ)))
        print("[flush_walk] --dry-run: nothing was executed")
        return 0

    # THE trap this project pays for in power cycles: there is
    # one TGEN task FSM, one set of CLST counters and one PMON freeze bit, so two
    # processes driving the device interleave their register writes and wedge it
    # past every software recovery. The probe's own tgen_check_ready() cannot
    # cover this -- a competing process BETWEEN tasks reads as idle, which is
    # precisely how the 2026-08-08 wedge happened. Refuse at the sweep level,
    # sharing bw_sweep's process scan rather than growing a second one.
    if not preflight_exclusive(args.force_shared):
        return 2

    print("[flush_walk] arming the BAR ...", flush=True)
    enable_bar(args.bdf)

    failed_row, failed_rc = None, 0
    for i, (home, op, occ) in enumerate(plan, 1):
        out_dir = os.path.join(raw_root, row_dir_name(home, op))
        os.makedirs(out_dir, exist_ok=True)
        cmd = child_argv(args, home, op, out_dir, occ)
        print("\n[%d/%d] %s,%s -> %s" % (i, len(plan), home.lower(), op, out_dir),
              flush=True)
        print("      $ %s" % " ".join(shlex.quote(c) for c in cmd), flush=True)
        t0 = time.monotonic()
        rc = stream_child(cmd, os.path.join(out_dir, "run.log"), args.timeout)
        dt = time.monotonic() - t0
        print("      rc=%d  (%.1f s)" % (rc, dt), flush=True)
        if rc != 0:
            failed_row, failed_rc = (home, op), rc
            break

    merged_result = os.path.join(run_dir, "result.csv")
    merged_samples = os.path.join(run_dir, "samples.csv")
    n_cells = merge_csv([os.path.join(raw_root, row_dir_name(h, o), "result.csv")
                         for h, o, _ in plan], merged_result, RESULT_COLUMNS)
    n_samp = merge_csv([os.path.join(raw_root, row_dir_name(h, o), "raw", "samples.csv")
                        for h, o, _ in plan], merged_samples, SAMPLE_COLUMNS)
    print("\n[flush_walk] merged %d cell rows -> %s" % (n_cells, merged_result))
    print("[flush_walk] merged %d sample rows -> %s" % (n_samp, merged_samples))
    summarize(merged_result)

    if failed_row is not None:
        abort(failed_row, failed_rc, args, run_dir)
        chown_to_sudo_user(run_dir)
        return 1

    try:
        run_plots(run_dir)
    except Exception as e:                       # never fail a sweep on a plot
        print("  WARN: plotting raised %r; the data is intact" % (e,), flush=True)
    chown_to_sudo_user(run_dir)
    print("\ndone -> %s" % run_dir)
    return 0


# ---------------------------------------------------------------------------
# Selftest - no root, no hardware
# ---------------------------------------------------------------------------

def _fake_result_rows(home, op, occ_list):
    rows = []
    for n in occ_list:
        st = "I" if n == 0 else "M"
        rows.append({c: "" for c in RESULT_COLUMNS})
        rows[-1].update({
            "case": "%s.CXL_%s.CXL_%s@%d" % (home, st, op, n),
            "home": home, "start_state": st, "op": op,
            "occ_lines": str(n), "occ_bytes": str(n * 64), "page": "2M",
            "reps": "16", "samples": "16",
            "median_ns": "%.1f" % (100.0 + 12.0 * n), "p25_ns": "95", "p75_ns": "110",
            "min_ns": "90", "max_ns": "130", "empty_median_ns": "100",
            "net_ns": "%.1f" % (12.0 * n),
            "ns_per_line": "" if n == 0 else "12.0",
            "cas_rd_s0": "0", "cas_wr_s0": "0", "cas_rd_s1": "0", "cas_wr_s1": "0",
            "rc": "0",
        })
    return rows


def _write_csv(path, columns, rows):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=columns)
        w.writeheader()
        for r in rows:
            w.writerow(r)


def do_selftest() -> int:
    checks = []

    def chk(name, ok, detail=""):
        checks.append((name, bool(ok), detail))

    # 1. the default row set: three ladders + two cross-partition controls
    rows = parse_rows(DEFAULT_ROWS)
    chk("rows/default", rows == [("S1", "FH"), ("S0", "FH"), ("HDM", "FD"),
                                 ("HDM", "FH"), ("S1", "FD")], repr(rows))
    chk("rows/controls",
        sorted(r for r in rows if is_cross_partition(*r)) == [("HDM", "FH"), ("S1", "FD")],
        "cross rows = %s" % [r for r in rows if is_cross_partition(*r)])

    # 2. both notations parse to the same thing, duplicates collapse
    chk("rows/flat", parse_rows("s1,FH,hdm,FD") == [("S1", "FH"), ("HDM", "FD")])
    chk("rows/paired", parse_rows("s1:FH  hdm/FD") == [("S1", "FH"), ("HDM", "FD")])
    chk("rows/dedup", parse_rows("s1:FH,s1:FH") == [("S1", "FH")])

    # 3. bad tokens are refused, not silently dropped
    for bad in ("s2:FH", "s1:R", "s1:F", "s1", ""):
        try:
            parse_rows(bad)
            chk("rows/reject %r" % bad, False, "accepted a bad row")
        except ValueError:
            chk("rows/reject %r" % bad, True)

    # 4. the HDM gate
    chk("gate/closed", gate_hdm_rows(rows, False) == [("S1", "FH"), ("S0", "FH"),
                                                      ("S1", "FD")])
    chk("gate/open", gate_hdm_rows(rows, True) == rows)

    # 5. ladders follow the SEEDED lines' home, and stay inside each cache
    chk("ladder/host", default_ladder("S1")[-1] == 4096, str(default_ladder("S1")))
    chk("ladder/hdm", default_ladder("HDM")[-1] == 1024, str(default_ladder("HDM")))
    chk("ladder/cross", default_ladder("HDM") == LADDER_HDM,
        "an hdm,FH control seeds the HDM$, so it uses the HDM$ ladder")

    # 6. child argv
    args = parse_args(["--bdf", "0000:aa:00.1", "--reps", "8", "--imc",
                       "--allow-device-hdm"])
    a_host = child_argv(args, "S1", "FH", "/tmp/x", [0, 64])
    a_hdm = child_argv(args, "HDM", "FD", "/tmp/y", [0, 64])
    chk("argv/home-uppercase", "--home" in a_host
        and a_host[a_host.index("--home") + 1] == "S1")
    chk("argv/occ", a_host[a_host.index("--occ-lines") + 1] == "0,64")
    chk("argv/imc", "--imc" in a_host)
    chk("argv/hdm-gate-on-hdm-row", "--allow-device-hdm" in a_hdm)
    chk("argv/hdm-gate-off-host-row", "--allow-device-hdm" not in a_host)

    # 7. the CSV merge: header is the contract, rows concatenate in row order
    with tempfile.TemporaryDirectory() as td:
        srcs = []
        want = 0
        for home, op in [("S1", "FH"), ("HDM", "FD")]:
            p = os.path.join(td, "raw", row_dir_name(home, op), "result.csv")
            rws = _fake_result_rows(home, op, default_ladder(home))
            _write_csv(p, RESULT_COLUMNS, rws)
            srcs.append(p)
            want += len(rws)
        srcs.append(os.path.join(td, "raw", "nope", "result.csv"))   # missing row
        out = os.path.join(td, "result.csv")
        n = merge_csv(srcs, out, RESULT_COLUMNS)
        chk("merge/count", n == want, "%d rows (want %d)" % (n, want))
        with open(out, newline="") as fh:
            rd = csv.DictReader(fh)
            hdr = list(rd.fieldnames or [])
            got = list(rd)
        chk("merge/header", hdr == RESULT_COLUMNS, str(hdr[:3]))
        chk("merge/order", got[0]["home"] == "S1" and got[-1]["home"] == "HDM")
        chk("merge/case-name",
            got[1]["case"] == "S1.CXL_M.CXL_FH@1", got[1]["case"])

        # a drifted header still merges by name, and reports the drift
        p = os.path.join(td, "raw", "drift", "result.csv")
        _write_csv(p, RESULT_COLUMNS[:-1], [{c: "1" for c in RESULT_COLUMNS[:-1]}])
        n2 = merge_csv([p], os.path.join(td, "drift.csv"), RESULT_COLUMNS)
        chk("merge/drift", n2 == 1)

        # samples merge on its own (smaller) contract
        sp = os.path.join(td, "raw", "s1_FH", "raw", "samples.csv")
        _write_csv(sp, SAMPLE_COLUMNS,
                   [{"case": "S1.CXL_M.CXL_FH@64", "home": "S1",
                     "start_state": "M", "op": "FH", "occ_lines": "64",
                     "rep": str(i), "phase": ph, "cycles": "400",
                     "latency_ns": "1000"}
                    for i in range(3) for ph in ("flush", "empty")])
        n3 = merge_csv([sp], os.path.join(td, "samples.csv"), SAMPLE_COLUMNS)
        chk("merge/samples", n3 == 6, str(n3))

        # 8. the child plumbing: tee to the log, and kill a hung child rather
        # than let the sweep hang on a wedged generator forever
        log = os.path.join(td, "ok.log")
        rc = stream_child([sys.executable, "-c", "print('hello from a child')"],
                          log, 30)
        body = open(log).read()
        chk("child/rc", rc == 0, "rc=%d" % rc)
        chk("child/tee", "hello from a child" in body)
        log2 = os.path.join(td, "hang.log")
        rc2 = stream_child([sys.executable, "-c", "import time; time.sleep(30)"],
                           log2, 1.0)
        chk("child/timeout", rc2 == -1 and "timed out" in open(log2).read(),
            "rc=%d" % rc2)

    failed = 0
    for name, ok, detail in checks:
        print("[%s] %-28s %s" % ("PASS" if ok else "FAIL", name, detail))
        failed += 0 if ok else 1
    print("[selftest] %d/%d checks passed" % (len(checks) - failed, len(checks)))
    return 1 if failed else 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def parse_args(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin-dir", default="bin", help="where flush_walk_probe lives")
    ap.add_argument("--out-dir", default="log",
                    help="parent of the run dir (repo rule: log/, never result/)")
    ap.add_argument("--bdf", default=DEFAULT_BDF, help="CXL device BDF")
    ap.add_argument("--reps", type=int, default=16,
                    help="repetitions per cell (one timed bulk flush each)")
    ap.add_argument("--states", default=DEFAULT_STATES,
                    help="seeded device states, comma list. I = seed nothing "
                         "(the empty-walk floor). Default %s" % DEFAULT_STATES)
    ap.add_argument("--occ-lines", default=None,
                    help="occupancy ladder, comma list of line counts. Default "
                         "is per-row and follows the SEEDED lines' home: "
                         "%s for a host-memory row, %s for an HDM row (the "
                         "HDM$ is 64 KiB / 1024 lines, above which occupancy "
                         "is unreachable)"
                         % (",".join(map(str, LADDER_HOST)),
                            ",".join(map(str, LADDER_HDM))))
    ap.add_argument("--window-bytes", type=int, default=DEFAULT_WINDOW_BYTES,
                    help="walked window (default %d = 2 MiB). The allocation is "
                         "NOT shrunk with it - shrinking the allocation below "
                         "2 MiB drops to 4 KiB pages and turns a capacity knee "
                         "into a conflict ramp" % DEFAULT_WINDOW_BYTES)
    ap.add_argument("--page", default=DEFAULT_PAGE, choices=["4K", "2M"],
                    type=str.upper,
                    help="page size of the window (default 2M; the probe takes "
                         "it case-insensitively)")
    ap.add_argument("--hdm-node", type=int, default=-1,
                    help="NUMA node backing the HDM (default: let the probe discover it)")
    ap.add_argument("--imc", action="store_true",
                    help="sample the iMC CAS counters over the timed flush window")
    ap.add_argument("--allow-device-hdm", action="store_true",
                    help="permit HDM-homed rows. A device request at an HDM PA "
                         "needs target_hdm=1 and misdriving that bit wedges the "
                         "DCOH MSHR until a power cycle, so the rows are gated")
    ap.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT_S,
                    help="per-row timeout in seconds (default %d)" % DEFAULT_TIMEOUT_S)
    ap.add_argument("--force-shared", action="store_true",
                    help="skip the exclusivity preflight and run even though "
                         "another process holds the TGEN / CLST / PMON. Two "
                         "drivers on one FSM is what needs a power cycle")
    ap.add_argument("--rows", default=DEFAULT_ROWS,
                    help="rows to run as home:op, comma separated. Default "
                         "'%s' - the three real ladders plus the two "
                         "cross-partition negative controls" % DEFAULT_ROWS)
    ap.add_argument("--dry-run", action="store_true",
                    help="print each row's argv and exit without touching the "
                         "device. bin/flush_walk_probe has its own --dry-run "
                         "(it resolves the node, the PA and the HDM gate first) "
                         "- run that one by hand to exercise the probe's gates")
    ap.add_argument("--selftest", action="store_true",
                    help="row parsing + CSV merge checks; no root, no hardware")
    return ap.parse_args(argv)


def main(argv=None) -> int:
    args = parse_args(argv)
    if args.selftest:
        return do_selftest()
    return sweep(args)


if __name__ == "__main__":
    sys.exit(main())
