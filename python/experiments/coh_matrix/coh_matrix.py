#!/usr/bin/env python3
"""coh_matrix — sweep the CXL coherence test matrix via bin/coh_runner.

Architecture (post-2026-05 refactor):
  - bin/coh_runner is the single C process that owns one cell end-to-end:
    it allocates the test buffer (so it knows the PA), runs CLST + CHA
    monitors with the buffer PA as the CLST filter, executes N repeats,
    and prints a machine-readable report (RESULT x N + CHA + CLST + SUMMARY).
  - This script just sweeps the matrix axes, builds the right
    coh_runner CLI invocation per cell, parses its stdout, and writes
    a CSV row per cell.

Common flags:
    --include host,hdm             which origins (default: host)
    --orderings RAR,RAW,WAR,WAW    which orderings (default: all 4)
    --directions A,B               which directions (default: both)
    --host-vars Hc,Hn              (default: both)
    --dev-vars   RD_NC,...         (default: all 6)
    --repeats N                    per-cell repeats (default 4)
    --repeat-gap-ms N              (default 1000)
    --buf-size BYTES               scratch-buffer test window, 64..4096 (default 4096)
    --buf-lines N                  alias for --buf-size (N * 64 B; 1..64)
    --no-clst-filter               disable CLST PA filter (default: on)
    --csv <path>                   output CSV path
"""

import argparse
import csv
import datetime
import os
import pathlib
import re
import shlex
import subprocess
import sys
import time

ORDERINGS  = ("RAR", "RAW", "WAR", "WAW")
DIRECTIONS = ("A", "B")
HOST_VARS  = ("Hc", "Hn")
DEV_RDS    = ("RD_NC", "RD_SHARED", "RD_OWNED")
DEV_WRS    = ("WR_NC", "WR_OWNED", "WR_NC_PUSH")
ORIGINS    = ("host", "hdm")

KNOWN_HANG_CELLS = set()


def device_runs_write(ordering, direction):
    first_is_w  = ordering in ("RAW", "WAW")
    second_is_w = ordering in ("WAR", "WAW")
    return second_is_w if direction == "A" else first_is_w


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def parse_args():
    ap = argparse.ArgumentParser(
        formatter_class=argparse.RawDescriptionHelpFormatter,
        description=__doc__.splitlines()[0],
        epilog=__doc__,
    )
    ap.add_argument("--bdf",     default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--log-dir", default="log")
    ap.add_argument("--csv",     default=None)

    ap.add_argument("--orderings",  default=",".join(ORDERINGS))
    ap.add_argument("--directions", default=",".join(DIRECTIONS))
    ap.add_argument("--host-vars",  default=",".join(HOST_VARS))
    ap.add_argument("--dev-reads",  default=",".join(DEV_RDS))
    ap.add_argument("--dev-writes", default=",".join(DEV_WRS))
    ap.add_argument("--include",    default="host",
                    help="origin axis subset: 'host' or 'host,hdm'")
    ap.add_argument("--cell", "--cells", action="append", default=None,
                    dest="cell", metavar="CELL[,CELL...]",
                    help="run only these cells instead of the full matrix; "
                         "comma-separated and/or repeat the flag, e.g. "
                         "--cell RAR.B.Hc.RD_SHARED.host,RAR.B.Hc.RD_SHARED.hdm")
    ap.add_argument("--limit",  type=int, default=0)

    ap.add_argument("--repeats",           type=int,   default=4)
    ap.add_argument("--repeat-gap-ms",     type=int,   default=1000)
    ap.add_argument("--buf-size",          type=int,   default=None,
                    help="scratch-buffer test window in bytes "
                         "(64..4096, 64-aligned; default 4096). The CLST "
                         "PA filter is set to this exact range, so a small "
                         "value keeps the monitor focused on the test PAs.")
    ap.add_argument("--buf-lines",         type=int,   default=None,
                    help="alias for --buf-size, expressed in cachelines "
                         "(1..64). --buf-size takes precedence if both set.")
    ap.add_argument("--pin-numa",          action="store_true",
                    help="No-op now (kept for backwards compatibility): "
                         "the host-origin buffer is mbind'd to a NUMA "
                         "node by default. Use --numa-node N to choose "
                         "the node, or --numa-node -1 to disable.")
    ap.add_argument("--numa-node",         type=int,   default=0,
                    help="NUMA node to mbind the host-origin buffer to. "
                         "Default 0 — required on hosts with "
                         "kernel.numa_balancing=1 to keep the buffer's "
                         "PA stable across repeats. Pass -1 to disable "
                         "binding (the per-line PA-drift check in "
                         "coh_run_cell will then log every migration on "
                         "stderr). Ignored for HDM cells.")
    ap.add_argument("--trigger-delay-ms",  type=int,   default=1500)
    ap.add_argument("--cha-interval-ms",   type=int,   default=500)
    ap.add_argument("--dealloc-settle-ms", type=int,   default=1000,
                    help="window after coh_free for the dealloc-phase "
                         "CLST monitor to catch evictions/writebacks")
    ap.add_argument("--dealloc-flush-gap-us", type=int, default=1000,
                    help="usleep between cleanup CLFLUSH lines in the "
                         "dealloc phase (default 1000; set 0 for the "
                         "old tight burst)")
    ap.add_argument("--inter-op-delay-us", type=int,   default=100000,
                    help="usleep between op1 and op2 within each repeat "
                         "(default 100000 = 0.1 s; gives the CHA directory "
                         "time to settle between back-to-back ops). Set to "
                         "0 to disable.")
    ap.add_argument("--pin-cpu",           type=int,   default=1)

    # Accept both --no-clst-filter and --no_clst_filter (user-typed style).
    ap.add_argument("--no-clst-filter", "--no_clst_filter",
                    action="store_true", dest="no_clst_filter",
                    help="disable CLST PA filter on coh_runner (default: filter on)")

    # Unified event trace (HDM monitor + TGEN trace). When --trace is set the
    # sweeper auto-names a per-cell merged-trace CSV under the run dir and
    # passes it to coh_runner --unified-trace-log. Default off, so a normal
    # sweep is byte-for-byte unchanged.
    ap.add_argument("--trace", action="store_true",
                    help="capture the HDM+TGEN unified event trace per cell "
                         "(coh_runner --trace --unified-trace-log). The merged "
                         "CSV lands at <run_dir>/trace_<id>_<cell>.csv.")
    ap.add_argument("--hdm-filter-addr", default=None,
                    help="HDM trace filter window start — a DEVICE-OFFSET byte "
                         "address (NOT the PA). Implies --trace.")
    ap.add_argument("--hdm-filter-lines", type=int, default=0,
                    help="HDM trace filter window length in cache lines "
                         "(0=off, capture all HDM beats). Implies --trace.")

    ap.add_argument("--per-cell-retries",    type=int, default=3,
                    help="retries before declaring a cell DEAD; each retry "
                         "is preceded by a CXL reset")
    ap.add_argument("--max-consecutive-hang", type=int, default=5)
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    # Resolve buf size: --buf-size wins, then --buf-lines, then default 4096.
    if args.buf_size is None:
        args.buf_size = (args.buf_lines * 64) if args.buf_lines else 4096
    if not (64 <= args.buf_size <= 4096) or args.buf_size % 64 != 0:
        sys.exit(f"--buf-size {args.buf_size} invalid: must be a multiple "
                 f"of 64 in [64, 4096]")

    # An HDM filter implies trace capture.
    if args.hdm_filter_addr is not None or args.hdm_filter_lines > 0:
        args.trace = True

    # NUMA bind defaults to node 0; --numa-node overrides (use -1 to
    # disable). --pin-numa is a back-compat no-op now that the default
    # is already "on".
    return args


# ---------------------------------------------------------------------------
# Matrix construction
# ---------------------------------------------------------------------------

def build_matrix(args):
    if args.cell:
        # args.cell is a list (action="append"); each entry may itself be a
        # comma-separated list of cells. Flatten, validate, yield each in the
        # order the user gave them.
        for chunk in args.cell:
            for cn in (c.strip() for c in chunk.split(",")):
                if not cn:
                    continue
                parts = cn.split(".")
                if len(parts) != 5:
                    sys.exit(f"bad --cell {cn!r} (need 5 dotted fields)")
                yield tuple(parts)
        return

    ords  = [o for o in args.orderings.split(",") if o]
    dirs  = [d for d in args.directions.split(",") if d]
    hvs   = [v for v in args.host_vars.split(",") if v]
    drs   = [v for v in args.dev_reads.split(",") if v]
    dws   = [v for v in args.dev_writes.split(",") if v]
    origs = [o for o in args.include.split(",") if o]

    for o in ords:
        for d in dirs:
            for hv in hvs:
                vars_pool = dws if device_runs_write(o, d) else drs
                for dv in vars_pool:
                    for orig in origs:
                        yield (o, d, hv, dv, orig)


def cell_name(t):
    return ".".join(t)


# ---------------------------------------------------------------------------
# coh_runner invocation + output parsing
# ---------------------------------------------------------------------------

# RESULT cell=... repeat=N page=K phys=0x... host_op_ns=... dev_op_ns=...
# dev_op_cycles=... cell_total_ns=... tgen=... rc=PASS|FAIL clst_h2d=...
# (Readback is no longer per-repeat — moved to DEALLOC_READBACK.)
RE_RESULT = re.compile(
    r"^RESULT\s+cell=(?P<cell>\S+)\s+repeat=(?P<repeat>\d+)\s+"
    r"page=(?P<page>\d+)\s+phys=(?P<phys>0x[0-9a-fA-F]+)\s+"
    r"host_op_ns=(?P<host_op_ns>\d+)\s+dev_op_ns=(?P<dev_op_ns>\d+)\s+"
    r"dev_op_cycles=(?P<dev_op_cycles>\d+)\s+"
    r"cell_total_ns=(?P<cell_total_ns>\d+)\s+"
    r"tgen=(?P<tgen>\S+)\s+rc=(?P<rc>\w+)\s+clst_h2d=(?P<clst_h2d>\d+)"
)

# DEALLOC_READBACK cell=<n> lines=N total_ns=N values=0xv0,0xv1,...
# One line per cell, after CLST_DEALLOC. Captures the values read back
# from main memory after the dealloc CLFLUSH burst (every touched line
# is Invalid in all caches at that point, so the loads necessarily hit
# DRAM / HDM).
RE_DEALLOC_READBACK = re.compile(
    r"^DEALLOC_READBACK\s+cell=(?P<cell>\S+)\s+"
    r"lines=(?P<lines>\d+)\s+total_ns=(?P<total_ns>\d+)\s+"
    r"values=(?P<values>\S*)"
)

# CHA socket=<s> NAME=<n> NAME=<n> ...
RE_CHA = re.compile(r"^CHA\s+socket=(\d+)\s+(.*)$")

# CHA_DEALLOC socket=<s> NAME=<n> NAME=<n> ...
# Per-socket deltas across the dealloc CLFLUSH burst; useful for telling
# host/CHA-side snoop loss from FPGA-side snoop loss when clst_h2d_dealloc
# falls short of repeats.
RE_CHA_DEALLOC = re.compile(r"^CHA_DEALLOC\s+socket=(\d+)\s+(.*)$")

# CLST h2d_total=N axistd0=N axistd1=N axisth0=N axisth1=N
RE_CLST = re.compile(r"^CLST\s+h2d_total=(\d+)\s+(.*)$")

# CLST_DEALLOC h2d_total=N axistd0=N axistd1=N axisth0=N axisth1=N
RE_CLST_DEALLOC = re.compile(r"^CLST_DEALLOC\s+h2d_total=(\d+)\s+(.*)$")

# SUMMARY cell=... repeats=N pass=P fail=F clst_h2d_total=N
#         [clst_h2d_dealloc_total=N]
RE_SUMMARY = re.compile(
    r"^SUMMARY\s+cell=(\S+)\s+repeats=(\d+)\s+pass=(\d+)\s+fail=(\d+)\s+"
    r"clst_h2d_total=(\d+)(?:\s+clst_h2d_dealloc_total=(\d+))?")


def parse_runner_output(text):
    """Parse all RESULT/CHA/CLST/SUMMARY lines from coh_runner's stdout.

    Returns a dict:
        {
          "repeats":   [{"page":, "phys":, "host_op_ns":, ..., "clst_h2d": }],
          "cha":       {socket_int: {event_name: int}},
          "clst":      {"h2d_total": int, "axistd0": int, ...},
          "summary":   {"pass": int, "fail": int, "clst_h2d_total": int},
        }
    Missing sections come back as empty dicts/lists.
    """
    out = {"repeats": [], "cha": {}, "cha_dealloc": {}, "clst": {},
           "clst_dealloc": {}, "dealloc_readback": {}, "summary": {}}
    for line in (text or "").splitlines():
        m = RE_RESULT.match(line)
        if m:
            d = m.groupdict()
            for k in ("repeat", "page", "host_op_ns", "dev_op_ns",
                      "dev_op_cycles", "cell_total_ns", "clst_h2d"):
                d[k] = int(d[k])
            out["repeats"].append(d)
            continue
        m = RE_DEALLOC_READBACK.match(line)
        if m:
            vals_str = m.group("values")
            values = [v for v in vals_str.split(",") if v]
            out["dealloc_readback"] = {
                "cell": m.group("cell"),
                "lines": int(m.group("lines")),
                "total_ns": int(m.group("total_ns")),
                "values": values,
            }
            continue
        # CHA_DEALLOC must be checked before CHA (CHA is a prefix).
        m = RE_CHA_DEALLOC.match(line)
        if m:
            sock = int(m.group(1))
            ev = {}
            for tok in m.group(2).split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    try: ev[k] = int(v)
                    except ValueError: pass
            out["cha_dealloc"][sock] = ev
            continue
        m = RE_CHA.match(line)
        if m:
            sock = int(m.group(1))
            ev = {}
            for tok in m.group(2).split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    try: ev[k] = int(v)
                    except ValueError: pass
            out["cha"][sock] = ev
            continue
        # CLST_DEALLOC must be checked before CLST (CLST is a prefix).
        m = RE_CLST_DEALLOC.match(line)
        if m:
            out["clst_dealloc"]["h2d_total"] = int(m.group(1))
            for tok in m.group(2).split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    try: out["clst_dealloc"][k] = int(v)
                    except ValueError: pass
            continue
        m = RE_CLST.match(line)
        if m:
            out["clst"]["h2d_total"] = int(m.group(1))
            for tok in m.group(2).split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    try: out["clst"][k] = int(v)
                    except ValueError: pass
            continue
        m = RE_SUMMARY.match(line)
        if m:
            summary = {
                "cell": m.group(1),
                "repeats": int(m.group(2)),
                "pass": int(m.group(3)),
                "fail": int(m.group(4)),
                "clst_h2d_total": int(m.group(5)),
            }
            if m.group(6) is not None:
                summary["clst_h2d_dealloc_total"] = int(m.group(6))
            out["summary"] = summary
    return out


def run_cell(args, cell_tuple, run_dir, id_tag, name_tag):
    """Invoke coh_runner for one cell.

    id_tag    : zero-padded numeric id (used to name clst beat logs).
    name_tag  : "{id}-{cell}"; used for the runner stdout archive.
    """
    cn = cell_name(cell_tuple)
    clst_test_log    = os.path.join(run_dir, f"clst_{id_tag}_test_{cn}.log")
    clst_dealloc_log = os.path.join(run_dir, f"clst_{id_tag}_dealloc_{cn}.log")
    cmd = [
        "sudo", os.path.join(args.bin_dir, "coh_runner"),
        args.bdf,
        "--cell", cn,
        "--repeats", str(args.repeats),
        "--repeat-gap-ms", str(args.repeat_gap_ms),
        "--trigger-delay-ms", str(args.trigger_delay_ms),
        "--dealloc-settle-ms", str(args.dealloc_settle_ms),
        "--dealloc-flush-gap-us", str(args.dealloc_flush_gap_us),
        "--inter-op-delay-us", str(args.inter_op_delay_us),
        "--buf-size", str(args.buf_size),
        "--numa-node", str(args.numa_node),
        "--pin-cpu", str(args.pin_cpu),
        "--cha-interval-ms", str(args.cha_interval_ms),
        "--clst-beat-log-test",    clst_test_log,
        "--clst-beat-log-dealloc", clst_dealloc_log,
        "--cha-row-log",           os.path.join(run_dir, f"cha_{name_tag}.log"),
    ]
    if args.no_clst_filter:
        cmd.append("--no-clst-filter")
    if args.trace:
        trace_log = os.path.join(run_dir, f"trace_{id_tag}_{cn}.csv")
        cmd += ["--unified-trace-log", trace_log]
        if args.hdm_filter_addr is not None:
            cmd += ["--hdm-filter-addr", str(args.hdm_filter_addr)]
        if args.hdm_filter_lines > 0:
            cmd += ["--hdm-filter-lines", str(args.hdm_filter_lines)]
    if args.verbose:
        print(f"[coh_matrix] $ {' '.join(shlex.quote(c) for c in cmd)}")

    # Timeout: trigger-delay + repeats*(repeat_gap + ~2s tgen) +
    #          dealloc settle + margin.
    timeout = (args.trigger_delay_ms + args.repeats
               * (args.repeat_gap_ms + 2500)
               + args.dealloc_settle_ms
               + args.repeats * (args.dealloc_flush_gap_us / 1000.0)) / 1000 + 30
    started = time.time()
    try:
        proc = subprocess.run(cmd, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True,
                              timeout=timeout)
        rc = proc.returncode
        out = proc.stdout or ""
    except subprocess.TimeoutExpired as e:
        rc = -1
        out = e.stdout.decode() if isinstance(e.stdout, bytes) else (e.stdout or "")
        out += "\n(timed out)\n"
    elapsed = time.time() - started

    # Archive raw runner stdout per cell for forensic browsing.
    with open(os.path.join(run_dir, f"runner_{name_tag}.log"), "w") as f:
        f.write(out)
    return rc, out, elapsed


def issue_reset(args):
    cmd = ["sudo", os.path.join(args.bin_dir, "tgen_test"),
           args.bdf, "--reset-only"]
    print(f"[coh_matrix] reset: {' '.join(cmd)}")
    try:
        proc = subprocess.run(cmd, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, timeout=30)
        return proc.returncode == 0
    except subprocess.TimeoutExpired:
        return False


# ---------------------------------------------------------------------------
# CSV columns + predicted snoop count
# ---------------------------------------------------------------------------

CSV_COLUMNS = [
    "id",
    "cell", "ordering", "direction", "host_var", "dev_var", "origin",
    "status",
    "repeats_pass", "repeats_fail",
    "host_op_ns_avg", "dev_op_ns_avg", "dev_op_cycles_avg",
    "cell_total_ns_avg",
    "dealloc_readback_ns", "dealloc_readback_values",
    "phys_first",
    "cha_snp_s0", "cha_dir_s0", "cha_miss_s0",
    "cha_snp_s1", "cha_dir_s1", "cha_miss_s1",
    "cha_snp_dealloc_s0", "cha_dir_dealloc_s0", "cha_miss_dealloc_s0",
    "cha_snp_dealloc_s1", "cha_dir_dealloc_s1", "cha_miss_dealloc_s1",
    "predicted_clst_h2d", "clst_h2d_total",
    "clst_axistd0", "clst_axistd1", "clst_axisth0", "clst_axisth1",
    "predicted_clst_h2d_dealloc", "clst_h2d_dealloc_total",
    "clst_dealloc_axistd0", "clst_dealloc_axistd1",
    "clst_dealloc_axisth0", "clst_dealloc_axisth1",
    # Phase-independent "put-together" count = test + dealloc. The per-phase
    # split jitters (Hc/Hn and the test/dealloc-boundary race move snoops
    # between buckets); the sum is the stable, comparable number.
    "predicted_clst_h2d_combined", "clst_h2d_combined",
    "elapsed_s",
]

# Slim CSV — a five-column digest written alongside the full coh_matrix.csv
# so quick eyeballing of the test/dealloc snoop counts doesn't require
# scrolling past 30+ columns. Same rows, same order, fewer columns.
CSV_SLIM_COLUMNS = [
    "id", "cell", "phys_first",
    "clst_h2d_total", "clst_h2d_dealloc_total", "clst_h2d_combined",
    "predicted_clst_h2d_combined",
]


# DCOH end-state after an *allocating* device op (before any host op acts
# on it). Non-allocating dev_vars leave no device copy and are absent here:
#   RD_NC=RdCurr (no fill), WR_NC=WOWrInvF (no alloc), WR_NC_PUSH=ItoMWr
#   (pushes to host LLC, no device alloc).
_DEV_ALLOC_STATE = {"RD_SHARED": "S", "RD_OWNED": "E", "WR_OWNED": "M"}


def _host_op_is_write(cell_tuple):
    """Is the host op a write?

    The ordering string is "{2nd_op}A{1st_op}" per the "X-After-Y" naming
    (e.g. RAW = Read-after-Write → 1st op = Write = string[2], 2nd op =
    Read = string[0]; matches coh_first/second_op_is_write in coh_test.c).
    DIR_A → host runs the 1st op (string[2]); DIR_B → host runs the 2nd
    op (string[0])."""
    ordering, direction, _hv, _dv, _orig = cell_tuple
    return (ordering[0] == "W") if direction == "B" else (ordering[2] == "W")


# NOTE (2026-05-29): the previous model — "count a host SnpInv, HDM=0" —
# under/mis-predicted in three ways the per-beat CLST logs make plain
# (see doc/host_runner_spec.md §2.4 and the IP UG Table 14 "State
# Transitions"):
#   (1) a host *read* of a device-owned line snoops too (E→S downgrade,
#       M→I invalidate) — not just host-initiated SnpInv;
#   (2) HDM is NOT 0: the device is the home agent of its own memory, so
#       every host CXL.mem access to HDM reaches the DCOH and is surfaced
#       as a host-sourced CLST beat — including a *non-state-changing*
#       S→S on a plain shared read (a SnpData that the host home would
#       have elided for host-attached memory);
#   (3) on HDM a host load_nc of a device-Modified line double-counts:
#       the load drives M→I and the clflush then invalidates the Shared
#       copy the DCOH re-allocates while servicing the read of its own HDM.
# The model below is the device-cache lifecycle that reproduces every
# stable cell in the 5-run sweep.

def predict_clst_h2d(cell_tuple, repeats):
    """Predicted host→device snoop count during the TEST phase, ×repeats.

    A test-phase host-sourced snoop only happens in DIR_B (device caches
    first, then the host op acts on the cached line); in DIR_A the host op
    precedes the device's allocation, so there is nothing to snoop (→0).
    Given a device-cached line in state S/E/M:
      - host store (Hc store, or Hn MOVNTI): invalidates the device → repeats
      - host plain load (Hc+R):
          * device S: host-attached → 0 (S+S coexist; the host home grants
            the read without snooping the device); HDM → repeats (the read
            is a CXL.mem MemRd w/ SnpData; the device, as home of its own
            memory, surfaces it as a no-op S→S beat)
          * device E/M → repeats (E→S downgrade or M→I invalidate)
      - host load_nc (Hn+R = load + clflush):
          * device M on HDM → 2·repeats (load M→I, then clflush invalidates
            the Shared copy the DCOH re-allocates servicing the read)
          * else → repeats
    """
    _ord, direction, host_var, dev_var, origin = cell_tuple
    state = _DEV_ALLOC_STATE.get(dev_var)
    if state is None:        return 0       # non-allocating dev op
    if direction != "B":     return 0       # DIR_A: host op precedes alloc
    if _host_op_is_write(cell_tuple):
        return repeats                       # store / MOVNTI invalidates device
    # host read
    if host_var == "Hc":                     # plain cacheable load
        if state == "S":
            return 0 if origin == "host" else repeats
        return repeats                       # E→S / M→I
    # Hn: load + clflush
    if state == "M" and origin == "hdm":
        return 2 * repeats                   # M→I (load) + S→I (clflush of re-fill)
    return repeats


def predict_clst_h2d_dealloc(cell_tuple, repeats):
    """Predicted host→device snoop count during the DEALLOC phase, ×repeats.
    The phase fires one CLFLUSH per touched line; each is a counted snoop
    iff the device still holds a copy of that line at cleanup.

      - non-allocating dev_var → 0
      - DIR_A: device caches *after* the host op and retains to cleanup → repeats
      - DIR_B:
          * host store / Hn load_nc: device already invalidated in-test → 0
          * host plain load (Hc+R):
              - device S or E: device retains S → repeats
              - device M: host-attached → 0 (the host read invalidated it,
                M→I); HDM → repeats (the DCOH re-allocates its own line in S,
                which the cleanup CLFLUSH then invalidates)
    """
    _ord, direction, host_var, dev_var, origin = cell_tuple
    state = _DEV_ALLOC_STATE.get(dev_var)
    if state is None:        return 0
    if direction != "B":     return repeats         # DIR_A: device retains to cleanup
    if _host_op_is_write(cell_tuple):  return 0      # store invalidated device
    if host_var == "Hn":               return 0      # load_nc clflush invalidated in-test
    if state in ("S", "E"):            return repeats  # Hc read: device retains S
    return 0 if origin == "host" else repeats          # M: host invalidated; HDM re-fills S


def predict_clst_h2d_combined(cell_tuple, repeats):
    """Phase-independent prediction = test + dealloc. The split between the
    two buckets is an artifact of *when* a CLFLUSH/invalidation lands (in
    the test op for Hn vs the cleanup for Hc, and the test/dealloc-boundary
    race) — only the sum is stable run-to-run. This is the number to compare
    when the per-phase split jitters."""
    return (predict_clst_h2d(cell_tuple, repeats)
            + predict_clst_h2d_dealloc(cell_tuple, repeats))


def avg(seq):
    seq = list(seq)
    return int(sum(seq) / len(seq)) if seq else ""


def make_row(cell_tuple, parsed, status, elapsed_s, repeats_setting, row_id):
    o, d, hv, dv, orig = cell_tuple
    row = {c: "" for c in CSV_COLUMNS}
    row.update({
        "id": row_id,
        "cell": cell_name(cell_tuple),
        "ordering": o, "direction": d, "host_var": hv,
        "dev_var": dv, "origin": orig,
        "status": status,
        "elapsed_s": f"{elapsed_s:.2f}",
        "predicted_clst_h2d":          predict_clst_h2d(cell_tuple, repeats_setting),
        "predicted_clst_h2d_dealloc":  predict_clst_h2d_dealloc(cell_tuple, repeats_setting),
        "predicted_clst_h2d_combined": predict_clst_h2d_combined(cell_tuple, repeats_setting),
    })
    reps = parsed.get("repeats", [])
    if reps:
        row["host_op_ns_avg"]    = avg(r["host_op_ns"]    for r in reps)
        row["dev_op_ns_avg"]     = avg(r["dev_op_ns"]     for r in reps)
        row["dev_op_cycles_avg"] = avg(r["dev_op_cycles"] for r in reps)
        row["cell_total_ns_avg"] = avg(r["cell_total_ns"] for r in reps)
        row["phys_first"]        = reps[0]["phys"]
    rb = parsed.get("dealloc_readback", {})
    if rb:
        row["dealloc_readback_ns"]     = rb.get("total_ns", "")
        # Space-separated keeps the CSV cell unambiguous if comma is the
        # delimiter; csv.writer will quote it if needed.
        row["dealloc_readback_values"] = " ".join(rb.get("values", []))
    summary = parsed.get("summary", {})
    if summary:
        row["repeats_pass"] = summary["pass"]
        row["repeats_fail"] = summary["fail"]
    cha = parsed.get("cha", {})
    for sock, label in ((0, "s0"), (1, "s1")):
        ev = cha.get(sock, {})
        row[f"cha_snp_{label}"]  = ev.get("SNOOPS_SENT.ALL", "")
        row[f"cha_dir_{label}"]  = ev.get("DIR_LOOKUP.SNP", "")
        row[f"cha_miss_{label}"] = ev.get("TOR_INSERTS.IA_MISS", "")
    cha_d = parsed.get("cha_dealloc", {})
    for sock, label in ((0, "s0"), (1, "s1")):
        ev = cha_d.get(sock, {})
        row[f"cha_snp_dealloc_{label}"]  = ev.get("SNOOPS_SENT.ALL", "")
        row[f"cha_dir_dealloc_{label}"]  = ev.get("DIR_LOOKUP.SNP", "")
        row[f"cha_miss_dealloc_{label}"] = ev.get("TOR_INSERTS.IA_MISS", "")
    clst = parsed.get("clst", {})
    if clst:
        row["clst_h2d_total"] = clst.get("h2d_total", "")
        row["clst_axistd0"]   = clst.get("axistd0", "")
        row["clst_axistd1"]   = clst.get("axistd1", "")
        row["clst_axisth0"]   = clst.get("axisth0", "")
        row["clst_axisth1"]   = clst.get("axisth1", "")
    clst_d = parsed.get("clst_dealloc", {})
    if clst_d:
        row["clst_h2d_dealloc_total"] = clst_d.get("h2d_total", "")
        row["clst_dealloc_axistd0"]   = clst_d.get("axistd0", "")
        row["clst_dealloc_axistd1"]   = clst_d.get("axistd1", "")
        row["clst_dealloc_axisth0"]   = clst_d.get("axisth0", "")
        row["clst_dealloc_axisth1"]   = clst_d.get("axisth1", "")
    # Measured "put-together" total = test + dealloc (only when both seen).
    t = clst.get("h2d_total") if clst else None
    d = clst_d.get("h2d_total") if clst_d else None
    if isinstance(t, int) and isinstance(d, int):
        row["clst_h2d_combined"] = t + d
    return row


def write_csv(path, rows, columns=None):
    cols = columns if columns is not None else CSV_COLUMNS
    with open(path, "w", newline="") as f:
        # extrasaction="ignore" lets us reuse the same row dicts for the
        # slim CSV without copying — keys not in @cols are dropped.
        w = csv.DictWriter(f, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow(r)


def print_terminal_summary(rows):
    if not rows:
        return
    print("\n========== COHERENCE MATRIX SUMMARY ==========")
    cols = ("id", "cell", "status",
            "host_op_ns_avg", "dev_op_ns_avg", "dev_op_cycles_avg",
            "predicted_clst_h2d", "clst_h2d_total",
            "predicted_clst_h2d_dealloc", "clst_h2d_dealloc_total",
            "predicted_clst_h2d_combined", "clst_h2d_combined")
    widths = {c: max(len(c), max(len(str(r.get(c, "") or "")) for r in rows))
              for c in cols}
    print(" | ".join(f"{c:<{widths[c]}}" for c in cols))
    print("-+-".join("-" * widths[c] for c in cols))
    counts = {}
    for r in rows:
        st = r.get("status", "")
        counts[st] = counts.get(st, 0) + 1
        print(" | ".join(f"{str(r.get(c, '') or ''):<{widths[c]}}" for c in cols))
    print("\n" + ", ".join(f"{k}={v}" for k, v in counts.items() if v))


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

class _Tee:
    def __init__(self, stream, fobj):
        self.stream = stream; self.fobj = fobj
    def write(self, s):
        self.stream.write(s); self.fobj.write(s); self.fobj.flush()
    def flush(self):
        self.stream.flush(); self.fobj.flush()


def _chown_to_sudo_user(path):
    """If invoked via sudo, chown @path (recursively if dir) back to the
    real user so they can read/edit/delete the logs without sudo. No-op
    when not under sudo or when the path doesn't exist."""
    uid = os.environ.get("SUDO_UID")
    gid = os.environ.get("SUDO_GID")
    if not (uid and gid):
        return
    uid, gid = int(uid), int(gid)
    try:
        if os.path.isdir(path):
            for root, dirs, files in os.walk(path):
                os.chown(root, uid, gid)
                for f in files:
                    try: os.chown(os.path.join(root, f), uid, gid)
                    except OSError: pass
        else:
            os.chown(path, uid, gid)
    except OSError:
        pass


def main():
    args = parse_args()
    if os.geteuid() != 0:
        sys.exit("must run as root (subprocesses need it)")

    pathlib.Path(args.log_dir).mkdir(parents=True, exist_ok=True)
    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    tag = "_".join(o for o in args.include.split(",") if o) or "all"
    run_dir = os.path.join(args.log_dir, f"coh_matrix_{tag}_{ts}")
    pathlib.Path(run_dir).mkdir(parents=True, exist_ok=True)

    csv_path = args.csv or os.path.join(run_dir, "coh_matrix.csv")
    run_log_path = os.path.join(run_dir, "coh_matrix.log")
    _run_log = open(run_log_path, "w")
    sys.stdout = _Tee(sys.stdout, _run_log)
    sys.stderr = _Tee(sys.stderr, _run_log)
    # Make the run dir + the live log writable by the invoking user so
    # they can tail -f / view partial state without sudo. Final chown
    # at end-of-main (the finally below) covers everything coh_runner
    # produces, including on ctrl-C.
    _chown_to_sudo_user(run_dir)
    try:
        _run_sweep(args, run_dir, csv_path, run_log_path)
    finally:
        _chown_to_sudo_user(run_dir)


def _run_sweep(args, run_dir, csv_path, run_log_path):
    cells = list(build_matrix(args))
    if args.limit > 0:
        cells = cells[:args.limit]

    # Run-level config dump — both terminal and coh_matrix.log.
    print("=" * 78)
    print(f"[coh_matrix] run started {datetime.datetime.now().isoformat(timespec='seconds')}")
    print(f"[coh_matrix] argv: {' '.join(shlex.quote(a) for a in sys.argv)}")
    print(f"[coh_matrix] run dir = {run_dir}")
    print(f"[coh_matrix] csv     = {csv_path}")
    print(f"[coh_matrix] log     = {run_log_path}")
    print("[coh_matrix] --- parameters ---")
    print(f"  bdf                 = {args.bdf}")
    print(f"  bin_dir             = {args.bin_dir}")
    print(f"  orderings           = {args.orderings}")
    print(f"  directions          = {args.directions}")
    print(f"  host_vars           = {args.host_vars}")
    print(f"  dev_reads           = {args.dev_reads}")
    print(f"  dev_writes          = {args.dev_writes}")
    print(f"  include (origins)   = {args.include}")
    print(f"  cells               = {','.join(args.cell) if args.cell else None}")
    print(f"  limit               = {args.limit}")
    print(f"  pin_cpu             = {args.pin_cpu}")
    print(f"  repeats             = {args.repeats}")
    print(f"  repeat_gap_ms       = {args.repeat_gap_ms}")
    print(f"  trigger_delay_ms    = {args.trigger_delay_ms}")
    print(f"  cha_interval_ms     = {args.cha_interval_ms}")
    print(f"  dealloc_settle_ms   = {args.dealloc_settle_ms}")
    print(f"  dealloc_flush_gap_us= {args.dealloc_flush_gap_us}")
    print(f"  inter_op_delay_us   = {args.inter_op_delay_us}")
    print(f"  buf_size            = {args.buf_size} B "
          f"({args.buf_size // 64} lines)")
    if args.numa_node >= 0:
        print(f"  numa_bind           = node {args.numa_node} "
              f"(mbind MPOL_BIND | MPOL_MF_MOVE | MPOL_MF_STRICT)")
    else:
        print(f"  numa_bind           = off "
              f"(PA-drift check in coh_run_cell will catch migrations)")
    print(f"  no_clst_filter      = {args.no_clst_filter}")
    print(f"  trace               = {args.trace}"
          + (f" (hdm_filter_addr={args.hdm_filter_addr} "
             f"hdm_filter_lines={args.hdm_filter_lines})"
             if args.trace else ""))
    print(f"  per_cell_retries    = {args.per_cell_retries}")
    print(f"  max_consecutive_hang= {args.max_consecutive_hang}")
    print(f"[coh_matrix] {len(cells)} cells to run")
    print("=" * 78)

    rows = []
    consec_hangs = 0
    id_width = max(2, len(str(len(cells))))

    for i, cell in enumerate(cells, 1):
        cn = cell_name(cell)
        id_tag = f"{i:0{id_width}d}"
        name_tag = f"{id_tag}-{cn}"

        if cn in KNOWN_HANG_CELLS:
            print(f"\n[{i}/{len(cells)}] {cn}  SKIPPED (known hang)")
            rows.append(make_row(cell, {}, "SKIPPED", 0.0, args.repeats, i))
            continue

        print(f"\n[{i}/{len(cells)}] {cn}  starting...")
        rc, out, elapsed = run_cell(args, cell, run_dir, id_tag, name_tag)
        parsed = parse_runner_output(out)
        summary = parsed.get("summary", {})

        if summary and summary.get("fail", 1) == 0 and rc == 0:
            status = "PASS"
            consec_hangs = 0
        else:
            status = "HANG"
            for attempt in range(1, args.per_cell_retries + 1):
                print(f"  attempt {attempt}/{args.per_cell_retries} failed "
                      f"(rc={rc}); reset + retry")
                issue_reset(args)
                retry_id_tag = f"{id_tag}r{attempt}"
                rc, out, elapsed = run_cell(
                    args, cell, run_dir,
                    retry_id_tag,
                    f"{id_tag}-{cn}_retry{attempt}")
                parsed = parse_runner_output(out)
                summary = parsed.get("summary", {})
                if summary and summary.get("fail", 1) == 0 and rc == 0:
                    status = "RECOVERED"
                    break
            if status == "HANG":
                consec_hangs += 1
            else:
                consec_hangs = 0

        row = make_row(cell, parsed, status, elapsed, args.repeats, i)
        print(f"  {status} | pass={row.get('repeats_pass','')}/{args.repeats} "
              f"host_op_avg={row.get('host_op_ns_avg','')}ns "
              f"dev_op_avg={row.get('dev_op_ns_avg','')}ns "
              f"clst_h2d={row.get('clst_h2d_total','')}/{row.get('predicted_clst_h2d','')} "
              f"dealloc={row.get('clst_h2d_dealloc_total','')}/{row.get('predicted_clst_h2d_dealloc','')} "
              f"combined={row.get('clst_h2d_combined','')}/{row.get('predicted_clst_h2d_combined','')} "
              f"cha_snp_dealloc=s0:{row.get('cha_snp_dealloc_s0','')}/"
              f"s1:{row.get('cha_snp_dealloc_s1','')}")
        rows.append(row)

        if consec_hangs >= args.max_consecutive_hang:
            print(f"\n[coh_matrix] {consec_hangs} consecutive hangs — "
                  f"aborting. Power-cycle to clear deep IP wedge.")
            for j, c2 in enumerate(cells[i:], i + 1):
                rows.append(make_row(c2, {}, "SKIPPED", 0.0,
                                      args.repeats, j))
            break

    write_csv(csv_path, rows)
    print(f"\n[coh_matrix] wrote CSV: {csv_path}")

    # Slim digest CSV — sibling of the main CSV with just the snoop-count
    # columns you usually scan first.
    if csv_path.endswith(".csv"):
        slim_path = csv_path[:-len(".csv")] + "_slim.csv"
    else:
        slim_path = csv_path + ".slim"
    write_csv(slim_path, rows, CSV_SLIM_COLUMNS)
    print(f"[coh_matrix] wrote slim CSV: {slim_path}")

    print_terminal_summary(rows)


if __name__ == "__main__":
    main()
