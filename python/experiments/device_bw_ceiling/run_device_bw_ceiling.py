#!/usr/bin/env python3
"""Drive a `device_bw_ceiling` campaign: take the rig, walk the matrix, reduce.

Design spec:   doc/specs/2026-09-01-device-bw-ceiling-ds.zh.md (the authority)
Results owner: doc/opened_issues/device_bw_ceiling/README.md
Actor:         bin/bw_run --actor device  (this experiment writes no C of its own)

THE QUESTION. How much CXL.cache bandwidth can this device push at host memory
in each direction, and WHICH LAYER stops it -- the traffic generator's AXI
interface, the CXL link, the IP's DCOH, or the host. Every cell is one
`bw_run` invocation at one offered-load rung; the ladder's knee is the
ceiling, and two witnesses say where it lives:

  the per-port BSTAT stall fraction   inside the device. stall ~ 0 at the
                                      ceiling means the GENERATOR ran out of
                                      issue slots; stall > 0.05 means
                                      something downstream pushed back.
  the CXL CM box flit counters        on the link. link_util ~ 1 means the
                                      LINK is full and no faster generator
                                      would help; link_util well under 1 at a
                                      ceiling means the limit is above the
                                      link.

WHY perf AND NOT bw_run's OWN PMON. `--pmon-group` / `--imc` take a CHA/iMC
bracket inside bw_run, and both live behind the same uncore freeze bit
(MSR 0x2ff0) that this campaign has to clear for `perf` to read anything at
all. Two owners of one freeze bit is how a run silently reads zeros. The link
counters are the only instrument this campaign needs, so `perf stat` brackets
the whole `bw_run` process and nothing inside it is programmed.

EIGHT EVENTS, NOT NINE. The uncore_cxlcm box has 8 counters. A ninth event
makes perf rotate them and every value comes back time-scaled at 88 %
enabled. The event dropped is RxC_FLITS.CTRL, which is exactly derivable:
VALID == PROT + CTRL is an identity of the box (measured to within 2 counts on
an idle link), and G_FLIT_ID checks it on the Tx side, where all four are
measured.

THE PERF WINDOW IS NOT THE HARDWARE WINDOW. perf brackets the whole process --
allocation, the CLFLUSH of the window, the stream, teardown -- which is ~5.3 s
around a 3.0 s stream. The link is idle for the difference (measured: ~2.2e3
flits/s with nothing running, against ~9e8/s under load), so the totals are
the stream's to within 1e-5. `link_util` therefore divides by `hw_s`, not by
the perf wall. A cell whose stream died early has no such guarantee and the
reducer refuses to compute util for it.
"""

import argparse
import fcntl
import json
import math
import os
import re
import shlex
import subprocess
import sys
import time
from datetime import datetime, timezone

# .../python/experiments/device_bw_ceiling/run_device_bw_ceiling.py
# -> four levels up is the repo root.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
BW_RUN = os.path.join(REPO, "bin", "bw_run")
DEV_READY = os.path.join(REPO, "scripts", "dev_ready.py")
LOGDIR = os.path.join(REPO, "log", "device_bw_ceiling")
# The SHARED rig lock. The FPGA traffic generator is a process singleton and
# every campaign in this repo takes THIS file, not a private one.
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")
REDUCER = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                       "reduce_device_bw_ceiling.py")

BDF = "0000:bd:00.1"

# `comm` is 15 bytes. A full binary name in this list matches NOTHING and the
# tenant wait silently becomes a no-op. `bw_run` is short enough to be exact,
# and it is this campaign's own actor, so a second copy of this campaign is
# caught by it too.
RIG_BINS = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|walker_probe"
    r"|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr"
    r"|hitme_s1_batch_|hitme_bwlat_pro|cha_imc_bottlen|imc_pa_map_prob"
    r"|dram_bwlat_prob|dram_rw_bwlat_p|rsf_ws_bwlat_pr|osb_upi_bwlat_p)$"
)

# ---- the frozen construction (ds §3) --------------------------------------
WS_BYTES = "1G"          # 1 GiB, far above the 60 MiB LLC and the 256 KiB
                         # DCOH host cache: every allocating hint misses, every
                         # nc op reaches DRAM.
HP = "2M"                # 640 x 2 MiB free per node; 1 GiB needs 512.
MAX_TIMES = "262144"     # ~330 us per task at the two-port ceiling, so the
                         # per-task host requeue gap is under 1 %.
PORTS = "2"              # the DEFAULT. One port caps at ~398 Mops/s, so every
                         # device plateau measured before the second port is
                         # that generator ceiling. The two `*_1p` rulers below
                         # run on ONE port deliberately -- see OPS.
SETUP = "cold"           # host-side CLFLUSH of the whole window before each
                         # cell, so no cell inherits the previous one's state.
LINES_PER_PASS = (1 << 30) // 64        # 16 Mi lines in the 1 GiB window
TARGET_STREAM_S = 3.0                   # hardware seconds per cell

# ---- the link constants (manifest, and the util denominator) --------------
# 68 B flit, 32 GT/s x16, 128b/130b:  32e9 * 16 * (128/130) / (68*8) flit/s.
# NOT corrected for SKP ordered sets or link-layer control flits (both under
# ~1 %), which is why link_util can legitimately read a little over 1.00 and
# why G_LINK_SANE's bound is 1.02 rather than 1.00.
F_LINK = 32e9 * 16.0 * (128.0 / 130.0) / (68.0 * 8.0)
PLD_CLOCK_HZ = 400e6                    # must match the loaded bitstream
INTERFACE_GBPS = 2 * PLD_CLOCK_HZ * 64 / 1e9   # 51.2 GB/s per direction

# ---- the CM box events (ds §5, uncore PMON guide §2.12.3 p338-339) --------
# (csv column, perf event spec). Order is the order perf prints them.
CXLCM_EVENTS = [
    ("cm_clockticks", "uncore_cxlcm/event=0x1,umask=0x1/"),   # CLOCKTICKS
    ("txc_valid",     "uncore_cxlcm/event=0x5,umask=0x1/"),   # TxC = H2D
    ("txc_prot",      "uncore_cxlcm/event=0x5,umask=0x2/"),
    ("txc_ctrl",      "uncore_cxlcm/event=0x5,umask=0x4/"),
    ("txc_nohdr",     "uncore_cxlcm/event=0x5,umask=0x8/"),
    ("rxc_valid",     "uncore_cxlcm/event=0x4b,umask=0x1/"),  # RxC = D2H
    ("rxc_prot",      "uncore_cxlcm/event=0x4b,umask=0x2/"),
    ("rxc_nohdr",     "uncore_cxlcm/event=0x4b,umask=0x8/"),
]

# ---- the rung ladders -----------------------------------------------------
# Aggregate offered load across BOTH ports, in Mops/s; 0 = unpaced.
#
# THREE LADDERS, NOT ONE, and the reason is written in ds rev 2: a ladder is
# only informative where it straddles the knee. The 2026-09-01 construction
# smoke put the write ceiling at ~398 Mops/s and the allocating-hint ceiling at
# 127-155, so the read ladder's upper rungs would have put five of seven write
# points on the flat and one below the knee.
RUNGS = {
    #                    the knee this ladder has to bracket
    "read_nc":  (100, 200, 400, 600, 700, 796, 0),   # ~796, the interface
    "write_nc": (100, 200, 300, 400, 600, 796, 0),   # ~398, the IP write path
    "clamp":    (50, 100, 200, 0),                   # 127-155, the DCOH
    "mix":      (200, 400, 796, 0),                  # per port: 100/200/398/-
    "solo_1p":  (100, 200, 300, 398, 0),             # ~398, ONE port's interface
}

# ---- the matrix (ds §4) ---------------------------------------------------
# op -> (dir, hint, p0_dir or None, ladder, budget_mops)
#
# BUDGET_MOPS IS NOT A RESULT. It is used for one thing only: choosing --loops
# so that every cell streams for about TARGET_STREAM_S seconds. It never
# reaches a CSV column, a gate or a figure. The values come from the
# 2026-09-01 construction smoke at 16-64 MiB and are deliberately rounded up,
# because an over-estimate costs a short cell and an under-estimate costs a
# long one.
#
# THE TWO `_1p` ROWS ARE THE MIXED ROW'S RULER, and they are not optional.
# `mix_nc` runs ONE reading port and ONE writing port. The thing to compare
# each of them against is that direction alone on ONE port -- NOT the
# two-port row's per-port rate. On the write side those differ by a lot: in
# `wr_nc` the two ports SHARE a path that caps near 398 Mops/s, so each gets
# ~199, while in `mix_nc` the single writing port has that path to itself.
# Measured against the two-port per-port rate the mixed writer looks 1.34x
# FASTER than solo, which would report "the write side is unaffected" for a
# port that is in fact 33 % down on what it can do alone.
OPS = (
    ("rd_nc",     ("rd", "nc",      None, "read_nc",  800.0, "2")),
    ("rd_shared", ("rd", "shared",  None, "clamp",    130.0, "2")),
    ("rd_owned",  ("rd", "owned",   None, "clamp",    130.0, "2")),
    ("wr_nc",     ("wr", "nc",      None, "write_nc", 400.0, "2")),
    ("wr_push",   ("wr", "nc_push", None, "write_nc", 410.0, "2")),
    ("wr_owned",  ("wr", "owned",   None, "clamp",    160.0, "2")),
    ("mix_nc",    ("rd", "nc",      "wr", "mix",      540.0, "2")),
    ("rd_nc_1p",  ("rd", "nc",      None, "solo_1p",  400.0, "1")),
    ("wr_nc_1p",  ("wr", "nc",      None, "solo_1p",  400.0, "1")),
)
OP_ORDER = tuple(n for n, _ in OPS)
OP_SPEC = dict(OPS)

ROWS = {"s1dram": "dram:1", "s0dram": "dram:0"}
ROW_ORDER = ("s1dram", "s0dram")        # device socket first, then across UPI

CSV_COLUMNS = (
    "schema,row,op,hint,dir_p1,dir_p0,ports,rung_mops,rep,loops,window_bytes,"
    "hw_s,wall_s,completed_ops,achieved_mops,gbps,ach_over_cap,"
    "bstat_cycles,"
    "bstat_p1_ar_valid,bstat_p1_ar_fire,bstat_p1_ar_stall_frac,"
    "bstat_p1_aw_valid,bstat_p1_aw_fire,bstat_p1_aw_stall_frac,"
    "bstat_p0_ar_valid,bstat_p0_ar_fire,bstat_p0_ar_stall_frac,"
    "bstat_p0_aw_valid,bstat_p0_aw_fire,bstat_p0_aw_stall_frac,"
    "p1_mops,p0_mops,"
    "cm_clockticks,perf_wall_s,"
    "txc_valid,txc_prot,txc_ctrl,txc_nohdr,"
    "rxc_valid,rxc_prot,rxc_ctrl,rxc_nohdr,"
    "flits_per_op_tx,flits_per_op_rx,link_util_tx,link_util_rx,"
    "bstat_ok,identities_ok,p0_verdict,rc,gate"
).split(",")
SCHEMA = 1


# ------------------------------------------------------------------ #
# pure helpers -- the selftest is written against exactly these        #
# ------------------------------------------------------------------ #

def loops_for(rung_mops, budget_mops, lines_per_pass=LINES_PER_PASS,
              target_s=TARGET_STREAM_S):
    """--loops so the stream runs for about @target_s hardware seconds.

    The expected rate is the offered load CLAMPED BY the op's budget ceiling.
    Without the clamp, a write cell paced at 796 Mops/s against a ~398 Mops/s
    path would be handed twice the loops it needs and run for six seconds
    instead of three -- doubling the campaign for rungs that are, by
    construction, the flat part of the ladder.
    """
    expected = budget_mops if rung_mops == 0 else min(float(rung_mops),
                                                      budget_mops)
    n = math.ceil(target_s * expected * 1e6 / float(lines_per_pass))
    return max(1, int(n))


def build_cmd(row, op, rung, loops, bdf=BDF, ws=WS_BYTES):
    """The exact bw_run command line for one cell. Pure."""
    d, hint, p0dir, _, _, ports = OP_SPEC[op]
    cmd = [BW_RUN,
           "--bdf", bdf,
           "--actor", "device",
           "--dir", d,
           "--hint", hint,
           "--target", ROWS[row],
           "--ws-bytes", ws,
           "--window-bytes", ws,
           "--hp", HP,
           "--loops", str(loops),
           "--max-times", MAX_TIMES,
           "--ports", ports,
           "--setup", SETUP,
           "--rate-mops", str(rung)]
    if p0dir:
        cmd += ["--p0-dir", p0dir]
    return cmd


def perf_prefix(out_path):
    """`perf stat` wrapper for one cell. Pure."""
    cmd = ["perf", "stat", "-a", "-x", ";", "-o", out_path]
    for _, ev in CXLCM_EVENTS:
        cmd += ["-e", ev]
    return cmd + ["--"]


def parse_notes(stdout):
    """The `notes : k=v;k=v` line of a bw_run report, as a dict.

    Absent keys are absent, not zero: bw_run prints a channel's counters only
    when that channel offered, so a read port has no `aw_*` keys at all. The
    caller decides what a missing key means for the column it is filling --
    which is why this does not default anything.
    """
    for line in stdout.splitlines():
        s = line.strip()
        if not s.startswith("notes"):
            continue
        _, _, body = s.partition(":")
        out = {}
        for kv in body.strip().split(";"):
            if "=" in kv:
                k, _, v = kv.partition("=")
                out[k.strip()] = v.strip()
        return out
    return {}


def parse_perf(text):
    """`perf stat -x ';'` output -> {event spec: count}.

    A run that could not be counted at all prints `<not counted>`; that must
    come back as None rather than 0, because 0 is also what a frozen uncore
    reads and the two need different verdicts (G_CLK catches the freeze).
    """
    out = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        f = line.split(";")
        if len(f) < 3:
            continue
        val, ev = f[0].strip(), f[2].strip()
        if not ev:
            continue
        try:
            out[ev] = float(val)
        except ValueError:
            out[ev] = None
    return out


def perf_wall_s(text):
    """The enabled-time column, in seconds -- perf's own view of the window.

    Taken from the first event with a usable value; every event of a
    non-multiplexed group shares it to within a microsecond.
    """
    for line in text.splitlines():
        f = line.strip().split(";")
        if len(f) >= 4 and f[2].strip():
            try:
                return float(f[3]) / 1e9
            except ValueError:
                continue
    return 0.0


def fnum(d, key, default=0.0):
    try:
        return float(d[key])
    except (KeyError, TypeError, ValueError):
        return default


def gates_for(rowd, idle_ok):
    """The gate string for one finished cell (ds §5). '' means PASS.

    Every gate here is a statement about the INSTRUMENT, never about the
    result: `stall_frac` is deliberately absent, because at a ceiling it is
    the finding (0 = the generator ran out of slots, > 0.05 = something
    downstream pushed back) and a finding must not be able to fail a row.
    """
    g = []
    if rowd["rc"] != 0:
        g.append("G_RC")
    if rowd["bstat_ok"] != 1 or rowd["identities_ok"] != 1:
        g.append("G_BSTAT")
    # Only on a TWO-port row. A `--ports 1` ruler leaves port 0 unarmed on
    # purpose, and `never_offered` is then the correct reading, not a fault.
    if rowd["ports"] == 2 and rowd["p0_verdict"] not in ("engaged", ""):
        g.append("G_P0")
    # The CM box clock. A frozen uncore (MSR 0x2ff0) reads 0 and every flit
    # column with it; the box idles near 1.94 GHz on this host.
    hz = (rowd["cm_clockticks"] / rowd["perf_wall_s"]
          if rowd["perf_wall_s"] > 0 else 0.0)
    if not (1.7e9 <= hz <= 2.2e9):
        g.append("G_CLK")
    # The Tx flit identity, which is what licenses deriving rxc_ctrl.
    tv, tp, tc = rowd["txc_valid"], rowd["txc_prot"], rowd["txc_ctrl"]
    if tv > 0 and abs(tv - (tp + tc)) > 0.01 * tv:
        g.append("G_FLIT_ID")
    # The pacer did what it was told. Only meaningful below the knee, so it is
    # advisory: a rung the path cannot serve is exactly what the ladder is for.
    if rowd["rung_mops"] > 0 and rowd["ach_over_cap"] < 0.95:
        g.append("G_CAP")
    if rowd["link_util_tx"] > 1.02 or rowd["link_util_rx"] > 1.02:
        g.append("G_LINK_SANE")
    if not idle_ok:
        g.append("G_IDLE")
    if rowd["hw_s"] < 1.0:
        g.append("G_SHORT")
    return "+".join(g)


# ------------------------------------------------------------------ #
# rig                                                                 #
# ------------------------------------------------------------------ #

def tenants():
    out = subprocess.run(["ps", "-eo", "pid=,comm="], capture_output=True,
                         text=True).stdout
    hits = []
    for line in out.splitlines():
        parts = line.split(None, 1)
        if len(parts) == 2 and RIG_BINS.match(parts[1].strip()):
            hits.append(line.strip())
    return hits


def wait_clear(clear_s, poll_s=5.0):
    clear, waited = 0.0, 0.0
    while True:
        t = tenants()
        if t:
            if clear > 0:
                print(f"[rig] busy again after {clear:.0f}s clear: {t}")
            clear = 0.0
        else:
            clear += poll_s
            if clear >= clear_s:
                print(f"[rig] clear for {clear:.0f}s -- taking it")
                return
        time.sleep(poll_s)
        waited += poll_s
        if waited % 300 == 0:
            print(f"[rig] still waiting, {waited:.0f}s")


def msr_read(reg):
    try:
        out = subprocess.run(["rdmsr", "-a", reg], capture_output=True,
                             text=True).stdout
        return sorted(set(x.strip() for x in out.split() if x.strip()))
    except FileNotFoundError:
        return []


def unfreeze_uncore():
    """Clear MSR 0x2ff0 on one CPU of each package.

    Every uncore tool in this repo leaves the global freeze bit set on exit,
    and perf then reads 0 from every box with no error of any kind. Written on
    one CPU per package because the register is package scope. Done ONLY under
    the rig lock: it reopens any other process's counter window.
    """
    done = []
    for cpu in ("0", "32"):
        rc = subprocess.run(["wrmsr", "-p", cpu, "0x2ff0", "0"],
                            capture_output=True, text=True).returncode
        if rc == 0:
            done.append(cpu)
    return done


def enable_bar(bdf):
    subprocess.run(["setpci", "-s", bdf, "COMMAND=0x006"], check=False)
    return subprocess.run(["setpci", "-s", bdf, "COMMAND"],
                          capture_output=True, text=True).stdout.strip()


def lnksta(bdf):
    out = subprocess.run(["lspci", "-s", bdf, "-vv"], capture_output=True,
                         text=True).stdout
    for line in out.splitlines():
        if "LnkSta:" in line:
            return line.strip()
    return ""


def dev_ready(bdf):
    r = subprocess.run([sys.executable, DEV_READY, bdf, "--quiet"],
                       capture_output=True, text=True)
    return r.returncode == 0


def reset_ladder(bdf):
    """TGEN soft reset then the CXL/PCIe reset ladder. Best effort."""
    subprocess.run([os.path.join(REPO, "bin", "tgen_test"), bdf,
                    "--reset-only"], capture_output=True, text=True)
    return dev_ready(bdf)


def idle_baseline(seconds=1.0):
    """One perf window with nothing running: the evidence that the link
    counters see only this campaign's traffic."""
    path = os.path.join("/tmp", f"dbc_idle_{os.getpid()}.perf")
    cmd = perf_prefix(path) + ["sleep", str(seconds)]
    subprocess.run(cmd, capture_output=True, text=True)
    text = open(path).read() if os.path.exists(path) else ""
    try:
        os.unlink(path)
    except OSError:
        pass
    vals = parse_perf(text)
    wall = perf_wall_s(text) or seconds
    out = {}
    for col, ev in CXLCM_EVENTS:
        v = vals.get(ev)
        out[col] = (v or 0.0) / wall
    out["window_s"] = wall
    return out


# ------------------------------------------------------------------ #
# the matrix                                                          #
# ------------------------------------------------------------------ #

def plan(rows, ops, reps):
    """Every cell, in run order (ds §4): rep outermost, then row, then op in
    the frozen order, then rung ASCENDING.

    Rep outermost is the whole point of the ordering: it puts any drift in the
    machine BETWEEN repetitions rather than between the ops being compared.
    Rung ascending is a safety rule -- two-port write streams are new
    territory, so the first rung that misbehaves is the smallest one.
    """
    cells = []
    for rep in range(1, reps + 1):
        for row in rows:
            for op in ops:
                ladder = RUNGS[OP_SPEC[op][3]]
                budget = OP_SPEC[op][4]
                # 0 (unpaced) sorts LAST: it is the largest offered load.
                for rung in sorted(ladder, key=lambda r: (r == 0, r)):
                    cells.append({"rep": rep, "row": row, "op": op,
                                  "rung": rung,
                                  "loops": loops_for(rung, budget)})
    return cells


def run_cell(cell, outdir, bdf, idle_ok, dry=False):
    """One bw_run under one perf bracket. Returns the CSV row dict."""
    row, op, rung, rep = cell["row"], cell["op"], cell["rung"], cell["rep"]
    d, hint, p0dir, _, _, ports = OP_SPEC[op]
    tag = f"{row}.{op}.r{rung}.p{rep}"
    logp = os.path.join(outdir, "raw", tag + ".log")
    perfp = os.path.join(outdir, "raw", tag + ".perf")
    cmd = perf_prefix(perfp) + build_cmd(row, op, rung, cell["loops"], bdf)

    if dry:
        print(shlex.join(cmd))
        return None

    t0 = time.time()
    proc = subprocess.run(cmd, capture_output=True, text=True)
    elapsed = time.time() - t0
    with open(logp, "w") as f:
        f.write(proc.stdout)
        f.write("\n---- stderr ----\n")
        f.write(proc.stderr)

    n = parse_notes(proc.stdout)
    ptext = open(perfp).read() if os.path.exists(perfp) else ""
    pv = parse_perf(ptext)

    hw_s = fnum(n, "hw_s")
    ops_done = fnum(n, "bstat_ops_done")
    # completed_ops comes from the hardware frame's own counter, not from the
    # loop arithmetic: a stream that died mid-task must not be credited with
    # the ops it was going to issue.
    m = re.search(r"completed=(\d+)", proc.stdout)
    if m:
        ops_done = float(m.group(1))
    achieved = ops_done / hw_s / 1e6 if hw_s > 0 else 0.0
    gbps = ops_done * 64.0 / hw_s / 1e9 if hw_s > 0 else 0.0

    cyc = fnum(n, "bstat_cycles")
    def port_mops(p):
        f = fnum(n, f"bstat_p{p}_ar_fire") + fnum(n, f"bstat_p{p}_aw_fire")
        return f / (cyc / PLD_CLOCK_HZ) / 1e6 if cyc > 0 else 0.0

    r = {c: "" for c in CSV_COLUMNS}
    r.update({
        "schema": SCHEMA, "row": row, "op": op, "hint": hint,
        "dir_p1": d, "dir_p0": (p0dir or d), "ports": int(ports),
        "rung_mops": rung, "rep": rep, "loops": cell["loops"],
        "window_bytes": 1 << 30,
        "hw_s": hw_s, "wall_s": fnum(n, "wall_s"),
        "completed_ops": int(ops_done),
        "achieved_mops": achieved, "gbps": gbps,
        "ach_over_cap": (achieved / rung if rung > 0 else 0.0),
        "bstat_cycles": int(cyc),
        "p1_mops": port_mops(1), "p0_mops": port_mops(0),
        "bstat_ok": int(fnum(n, "bstat_ok")),
        "identities_ok": 0 if "bstat_identities" in n else 1,
        "p0_verdict": n.get("bstat_p0", ""),
        "rc": proc.returncode,
    })
    for p in (1, 0):
        for ch in ("ar", "aw"):
            r[f"bstat_p{p}_{ch}_valid"] = int(fnum(n, f"bstat_p{p}_{ch}_valid"))
            r[f"bstat_p{p}_{ch}_fire"] = int(fnum(n, f"bstat_p{p}_{ch}_fire"))
            r[f"bstat_p{p}_{ch}_stall_frac"] = fnum(
                n, f"bstat_p{p}_{ch}_stall_frac")

    for col, ev in CXLCM_EVENTS:
        r[col] = pv.get(ev) if pv.get(ev) is not None else 0.0
    # RxC_FLITS.CTRL is the ninth event the box has no counter for. The
    # identity VALID == PROT + CTRL is checked on the Tx side by G_FLIT_ID.
    r["rxc_ctrl"] = r["rxc_valid"] - r["rxc_prot"]
    r["perf_wall_s"] = perf_wall_s(ptext)

    r["flits_per_op_tx"] = r["txc_valid"] / ops_done if ops_done else 0.0
    r["flits_per_op_rx"] = r["rxc_valid"] / ops_done if ops_done else 0.0
    r["link_util_tx"] = r["txc_valid"] / hw_s / F_LINK if hw_s > 0 else 0.0
    r["link_util_rx"] = r["rxc_valid"] / hw_s / F_LINK if hw_s > 0 else 0.0
    r["gate"] = gates_for(r, idle_ok)
    r["_elapsed"] = elapsed
    return r


# ------------------------------------------------------------------ #
# selftest                                                            #
# ------------------------------------------------------------------ #

SAMPLE_NOTES = (
    "  notes           : duty=0.9999;mops_wall=796.2772;hw_s=3.012761;"
    "wall_s=3.012948;ntasks=13156;err=0;loops=143;ports=2;chain=queued;"
    "mode=openloop;split=halves;p1_dir=rd;p0_dir=wr;p0_hint4=0x0;bstat_ok=1;"
    "bstat_ops_done=2399141888;bstat_cycles=1205203619;bstat_mops=796.26;"
    "bstat_p1_ar_valid=1199571764;bstat_p1_ar_stall=820;"
    "bstat_p1_ar_fire=1199570944;bstat_p1_ar_stall_frac=0.0000;"
    "bstat_p0_aw_valid=1199570944;bstat_p0_aw_stall=0;"
    "bstat_p0_aw_fire=1199570944;bstat_p0_aw_stall_frac=0.0000;"
    "bstat_p0=engaged;target_hdm=0;d2h_bypass=0\n")

SAMPLE_PERF = (
    "# started on Tue Sep  1 21:00:00 2026\n"
    "\n"
    "10267945678;;uncore_cxlcm/event=0x1,umask=0x1/;5134101849;100.00;;\n"
    "2766383079;;uncore_cxlcm/event=0x5,umask=0x1/;5134093770;100.00;;\n"
    "2766026426;;uncore_cxlcm/event=0x5,umask=0x2/;5134087468;100.00;;\n"
    "356655;;uncore_cxlcm/event=0x5,umask=0x4/;5134078025;100.00;;\n"
    "1351140696;;uncore_cxlcm/event=0x5,umask=0x8/;5134065130;100.00;;\n"
    "1222830215;;uncore_cxlcm/event=0x4b,umask=0x1/;5134048755;100.00;;\n"
    "1221976030;;uncore_cxlcm/event=0x4b,umask=0x2/;5134028619;100.00;;\n"
    "15;;uncore_cxlcm/event=0x4b,umask=0x8/;5134004163;100.00;;\n")


def selftest():
    fails = 0

    def check(c, m):
        nonlocal fails
        if not c:
            fails += 1
            print(f"  FAIL {m}")

    # ---- the tenant pattern ------------------------------------------------
    alts = RIG_BINS.pattern.replace("^(", "").replace(")$", "").split("|")
    check(all(len(p) <= 15 for p in alts),
          f"every alternative fits comm's 15 bytes: "
          f"{[p for p in alts if len(p) > 15]}")
    check("bw_run" in alts, "this campaign guards against its own actor")
    for name in ("bw_run", "dram_rw_bwlat_p", "coh_runner"):
        check(RIG_BINS.match(name), f"{name} is recognised as a rig tenant")
    for name in ("bash", "python3", "claude", "bw_run_x", ""):
        check(not RIG_BINS.match(name), f"{name!r} is NOT matched")

    # ---- the notes parser --------------------------------------------------
    n = parse_notes(SAMPLE_NOTES)
    check(n["hw_s"] == "3.012761", f"hw_s parsed: {n.get('hw_s')}")
    check(n["bstat_p1_ar_stall_frac"] == "0.0000", "p1 ar stall parsed")
    check(n["bstat_p0"] == "engaged", "the p0 verdict parsed")
    check(n["p0_dir"] == "wr", "the mixed row's p0 direction parsed")
    check("bstat_p0_ar_valid" not in n,
          "an absent channel key stays ABSENT -- bw_run prints a channel only "
          "when it offered, and 0 must not be invented here")
    check(parse_notes("nothing here") == {}, "a report with no notes line")

    # ---- the perf parser ---------------------------------------------------
    p = parse_perf(SAMPLE_PERF)
    check(len(p) == 8, f"all eight events parsed, got {len(p)}")
    check(p["uncore_cxlcm/event=0x5,umask=0x1/"] == 2766383079.0,
          "TxC VALID parsed")
    check(abs(perf_wall_s(SAMPLE_PERF) - 5.134101849) < 1e-6,
          f"the perf wall is seconds, got {perf_wall_s(SAMPLE_PERF)}")
    check(parse_perf("1;;ev;2;100.00;;\n<not counted>;;ev2;2;0.00;;\n")
          ["ev2"] is None,
          "<not counted> is None, not 0 -- 0 is what a FROZEN uncore reads")

    # ---- the eight events --------------------------------------------------
    check(len(CXLCM_EVENTS) == 8,
          f"exactly 8 events: the box has 8 counters and a 9th makes perf "
          f"multiplex every value, got {len(CXLCM_EVENTS)}")
    check(len({e for _, e in CXLCM_EVENTS}) == 8, "no event asked for twice")
    check(all(c in CSV_COLUMNS for c, _ in CXLCM_EVENTS),
          "every counted event has a CSV column")
    check("rxc_ctrl" in CSV_COLUMNS,
          "rxc_ctrl is a column even though it is derived")

    # ---- the link constant -------------------------------------------------
    check(abs(F_LINK - 926.7e6) / 926.7e6 < 0.01,
          f"F_link is ~926.7 M flit/s for 68 B flits at 32 GT/s x16, "
          f"got {F_LINK:.4g}")
    check(abs(INTERFACE_GBPS - 51.2) < 1e-9,
          f"the interface ceiling is 51.2 GB/s at 400 MHz, got {INTERFACE_GBPS}")

    # ---- loops -------------------------------------------------------------
    check(loops_for(796, 800.0) == 143, f"{loops_for(796, 800.0)} loops at 796")
    check(loops_for(100, 800.0) == 18, f"{loops_for(100, 800.0)} loops at 100")
    check(loops_for(0, 800.0) == 144, f"unpaced uses the budget ceiling")
    check(loops_for(796, 400.0) == loops_for(400, 400.0),
          "a rung ABOVE the op's ceiling is budgeted at the ceiling, not at "
          "the rung -- otherwise every flat write rung runs twice as long")
    check(loops_for(1, 800.0) >= 1, "loops is never 0")
    for op, (_, _, _, ladder, budget, _p) in OP_SPEC.items():
        for rung in RUNGS[ladder]:
            secs = loops_for(rung, budget) * LINES_PER_PASS / (budget * 1e6)
            check(secs <= 4.0,
                  f"{op} r{rung}: {secs:.1f} s at the budget ceiling is over "
                  f"the 4 s bound")

    # ---- the matrix --------------------------------------------------------
    cells = plan(ROW_ORDER, OP_ORDER, 3)
    per_row = sum(len(RUNGS[OP_SPEC[o][3]]) for o in OP_ORDER)
    check(len(cells) == per_row * len(ROW_ORDER) * 3,
          f"{len(cells)} cells, want {per_row * len(ROW_ORDER) * 3}")
    check([c["rep"] for c in cells] == sorted(c["rep"] for c in cells),
          "rep is the OUTERMOST loop, so drift lands between repetitions")
    first_rep = [c for c in cells if c["rep"] == 1]
    check(first_rep[0]["row"] == "s1dram",
          "the device's own socket runs first")
    check([c["op"] for c in first_rep if c["row"] == "s1dram"][:1]
          == [OP_ORDER[0]], "the op order is frozen and reads come first")
    for op in OP_ORDER:
        rungs = [c["rung"] for c in first_rep
                 if c["row"] == "s1dram" and c["op"] == op]
        check(rungs[-1] == 0,
              f"{op}: unpaced runs LAST (it is the largest offered load)")
        check(rungs[:-1] == sorted(rungs[:-1]),
              f"{op}: paced rungs ascend -- two-port writes are new territory "
              f"and the first rung that misbehaves must be the smallest")

    # ---- the ladders straddle their knees ----------------------------------
    for op, (_, _, _, ladder, budget, _p) in OP_SPEC.items():
        paced = [r for r in RUNGS[ladder] if r > 0]
        below = [r for r in paced if r < budget * 0.95]
        check(len(below) >= 2,
              f"{op}: only {len(below)} rung(s) below the ~{budget:.0f} Mops/s "
              f"knee; a ladder that does not straddle it measures nothing")
        check(max(paced) >= 0.95 * budget,
              f"{op}: the top paced rung {max(paced)} does not reach the "
              f"~{budget:.0f} Mops/s knee, so the ladder never saturates")
        check(0 in RUNGS[ladder],
              f"{op}: no unpaced rung. The unpaced point IS the ceiling "
              f"measurement; a ladder without it can only bound one.")

    # ---- the command line --------------------------------------------------
    for row in ROW_ORDER:
        for op in OP_ORDER:
            cmd = build_cmd(row, op, 400, 72)
            joined = shlex.join(cmd)
            check(shlex.split(joined) == cmd, f"{op}: argv round-trips")
            check("hdm" not in joined,
                  f"{op}: NO HDM. This campaign has only DRAM rows and "
                  f"--allow-device-hdm must never appear: {joined}")
            check("--allow-device-hdm" not in cmd and "--device-bias" not in cmd,
                  f"{op}: neither HDM flag is passed")
            want = "1" if op.endswith("_1p") else "2"
            check("--ports" in cmd and cmd[cmd.index("--ports") + 1] == want,
                  f"{op}: wanted --ports {want}")
            check(cmd[cmd.index("--setup") + 1] == "cold",
                  f"{op}: every cell starts cold")
            check(cmd.count("--rate-mops") == 1, f"{op}: one rate flag")
            check(cmd[cmd.index("--ws-bytes") + 1]
                  == cmd[cmd.index("--window-bytes") + 1],
                  f"{op}: the window is the whole allocation")
    mix = build_cmd("s1dram", "mix_nc", 0, 100)
    check("--p0-dir" in mix and mix[mix.index("--p0-dir") + 1] == "wr",
          "mix_nc gives port 0 the write direction")
    check(mix[mix.index("--dir") + 1] == "rd", "and port 1 the read direction")
    for op in OP_ORDER:
        if op != "mix_nc":
            check("--p0-dir" not in build_cmd("s1dram", op, 0, 10),
                  f"{op} is a same-direction row and must not carry --p0-dir")
    check(build_cmd("s1dram", "rd_nc_1p", 0, 10)[
              build_cmd("s1dram", "rd_nc_1p", 0, 10).index("--ports") + 1] == "1",
          "the mixed row's ruler runs ONE port -- comparing a mixed port to a "
          "two-port row's per-port rate reports a 33 % loss as a 34 % gain")
    check(build_cmd("s0dram", "rd_nc", 0, 10)[
              build_cmd("s0dram", "rd_nc", 0, 10).index("--target") + 1]
          == "dram:0", "s0dram targets node 0")

    # ---- perf prefix -------------------------------------------------------
    pp = perf_prefix("/tmp/x.perf")
    check(pp[-1] == "--", "the perf prefix ends with the argv separator")
    check(pp.count("-e") == 8, "eight -e flags")
    check("-a" in pp, "system-wide, which uncore boxes require")
    check("cycles" not in " ".join(pp) and "instructions" not in " ".join(pp),
          "no CORE events: this campaign counts link flits only")

    # ---- the gates ---------------------------------------------------------
    good = {c: 0 for c in CSV_COLUMNS}
    good.update({"rc": 0, "bstat_ok": 1, "identities_ok": 1, "ports": 2,
                 "p0_verdict": "engaged", "cm_clockticks": 1.0e10,
                 "perf_wall_s": 5.0, "txc_valid": 100.0, "txc_prot": 60.0,
                 "txc_ctrl": 40.0, "rung_mops": 400, "ach_over_cap": 0.99,
                 "link_util_tx": 0.98, "link_util_rx": 0.43, "hw_s": 3.0})
    check(gates_for(good, True) == "", f"a clean cell PASSES: {gates_for(good, True)}")
    check("G_IDLE" in gates_for(good, False), "a busy link fails G_IDLE")
    bad = dict(good); bad["cm_clockticks"] = 0.0
    check("G_CLK" in gates_for(bad, True), "a frozen uncore fails G_CLK")
    bad = dict(good); bad["txc_ctrl"] = 0.0
    check("G_FLIT_ID" in gates_for(bad, True),
          "a broken VALID==PROT+CTRL identity fails G_FLIT_ID")
    bad = dict(good); bad["ach_over_cap"] = 0.5
    check("G_CAP" in gates_for(bad, True), "a rung the path cannot serve")
    bad = dict(good); bad["rung_mops"] = 0; bad["ach_over_cap"] = 0.0
    check("G_CAP" not in gates_for(bad, True),
          "an UNPACED cell has no cap to miss")
    bad = dict(good); bad["p0_verdict"] = "never_offered"
    check("G_P0" in gates_for(bad, True), "a silent port 0 fails G_P0")
    bad = dict(good); bad["p0_verdict"] = "never_offered"; bad["ports"] = 1
    check("G_P0" not in gates_for(bad, True),
          "a --ports 1 ruler leaves port 0 unarmed ON PURPOSE; never_offered "
          "is the correct reading there, not a fault")
    bad = dict(good); bad["hw_s"] = 0.2
    check("G_SHORT" in gates_for(bad, True), "a truncated stream fails G_SHORT")
    bad = dict(good); bad["link_util_tx"] = 1.5
    check("G_LINK_SANE" in gates_for(bad, True), "an impossible util")
    bad = dict(good); bad["rc"] = 1; bad["bstat_ok"] = 0
    check(gates_for(bad, True).count("+") == 1
          and "G_RC" in gates_for(bad, True) and "G_BSTAT" in gates_for(bad, True),
          f"multiple gates join with '+': {gates_for(bad, True)}")

    # ---- paths -------------------------------------------------------------
    check(os.path.isfile(os.path.join(REPO, "Makefile")),
          f"REPO resolves to the repo root, got {REPO}")
    check(RIGLOCK == os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock"),
          "the rig lock is the SHARED one")
    check(LOGDIR.startswith(os.path.join(REPO, "log")),
          "output goes under log/, never result/")
    check(os.path.basename(BW_RUN) == "bw_run", "the actor is bw_run")
    check(len(CSV_COLUMNS) == len(set(CSV_COLUMNS)), "no duplicate CSV column")

    print("selftest: ok" if not fails else f"selftest: {fails} FAILURE(S)")
    return 1 if fails else 0


# ------------------------------------------------------------------ #
# main                                                                #
# ------------------------------------------------------------------ #

def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--rows", default=",".join(ROW_ORDER))
    ap.add_argument("--ops", default=",".join(OP_ORDER))
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--bdf", default=BDF)
    ap.add_argument("--label", default="")
    ap.add_argument("--clear-s", type=float, default=30.0)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--no-reduce", action="store_true")
    a = ap.parse_args()

    if a.selftest:
        return selftest()

    rows = [r.strip() for r in a.rows.split(",") if r.strip()]
    ops = [o.strip() for o in a.ops.split(",") if o.strip()]
    for r in rows:
        if r not in ROWS:
            print(f"REFUSED: unknown row {r!r}", file=sys.stderr)
            return 1
    for o in ops:
        if o not in OP_SPEC:
            print(f"REFUSED: unknown op {o!r}", file=sys.stderr)
            return 1
    if a.reps < 1:
        print("REFUSED: --reps must be >= 1", file=sys.stderr)
        return 1
    # Keep the frozen order whatever order the flags named them in.
    rows = [r for r in ROW_ORDER if r in rows]
    ops = [o for o in OP_ORDER if o in ops]

    cells = plan(rows, ops, a.reps)
    est = len(cells) * 5.5 / 60.0
    print(f"[plan] {len(cells)} cells "
          f"({len(rows)} row(s) x {len(ops)} op(s) x {a.reps} rep(s)), "
          f"~{est:.0f} min")

    if a.dry_run:
        for c in cells[:len(cells) // max(1, a.reps)]:
            run_cell(c, "/tmp", a.bdf, True, dry=True)
        print(f"[dry-run] {len(cells)} cells total; rep 1 shown")
        return 0

    if os.geteuid() != 0:
        print("REFUSED: needs root (MMIO via sysfs, hugepages, mlock, MSR, "
              "uncore perf). Re-run under sudo.", file=sys.stderr)
        return 1
    if not os.path.exists(BW_RUN):
        print(f"REFUSED: {BW_RUN} is not built (make bw_run)", file=sys.stderr)
        return 1

    stamp = datetime.now(timezone.utc).strftime("%Y%m%d_%H%M")
    rid = stamp + (f"_{a.label}" if a.label else "")
    out = os.path.join(LOGDIR, rid)
    os.makedirs(os.path.join(out, "raw"), exist_ok=True)
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)

    lock = open(RIGLOCK, "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        print(f"[rig] another run holds {RIGLOCK} -- waiting")
        fcntl.flock(lock, fcntl.LOCK_EX)
    lock.write(f"{os.getpid()} device_bw_ceiling "
               f"{datetime.now(timezone.utc).isoformat()}\n")
    lock.flush()
    print(f"[rig] lock acquired (pid {os.getpid()})")
    wait_clear(a.clear_s)

    msr_1a4 = msr_read("0x1a4")          # RECORDED, never written: this is a
    print(f"[msr] 0x1a4 as-found: {msr_1a4} (device-only run, not changed)")
    unfrozen = unfreeze_uncore()
    print(f"[msr] 0x2ff0 cleared on package cpus {unfrozen}")
    bar = enable_bar(a.bdf)
    print(f"[bar] COMMAND -> {bar}")
    link = lnksta(a.bdf)
    print(f"[link] {link}")

    base = idle_baseline(1.0)
    idle_ok = (base["txc_valid"] < 1e5 and base["rxc_valid"] < 1e5)
    print(f"[idle] TxC {base['txc_valid']:.0f}/s  RxC {base['rxc_valid']:.0f}/s "
          f"  CM clock {base['cm_clockticks'] / 1e9:.2f} GHz "
          f"-> {'quiet' if idle_ok else 'BUSY (G_IDLE will fail every cell)'}")

    manifest = {
        "experiment": "device_bw_ceiling",
        "schema_version": SCHEMA,
        "design_spec": "doc/specs/2026-09-01-device-bw-ceiling-ds.zh.md",
        "run_id": rid,
        "started_utc": datetime.now(timezone.utc).isoformat(),
        "git_sha": subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                                  capture_output=True, text=True).stdout.strip(),
        "argv": sys.argv,
        "bdf": a.bdf,
        "lnksta": link,
        "pcie_command": bar,
        "pld_clock_hz": PLD_CLOCK_HZ,
        "interface_gbps": INTERFACE_GBPS,
        "f_link_flits_per_s": F_LINK,
        "msr_1a4_before_run": msr_1a4,
        "msr_2ff0_unfrozen_cpus": unfrozen,
        "cxlcm_idle_baseline_per_s": base,
        "cxlcm_events": {c: e for c, e in CXLCM_EVENTS},
        "rig_lock": RIGLOCK,
        "rows": rows, "ops": ops, "reps": a.reps,
        "rungs": {k: list(v) for k, v in RUNGS.items()},
        "budget_mops": {o: OP_SPEC[o][4] for o in ops},
        "ws_bytes": WS_BYTES, "hp": HP, "setup": SETUP,
        "ports_by_op": {o: OP_SPEC[o][5] for o in ops},
        "max_times": MAX_TIMES,
        "cells": [],
    }

    csvp = os.path.join(out, "result.csv")
    fcsv = open(csvp, "w")
    fcsv.write(",".join(CSV_COLUMNS) + "\n")
    fcsv.flush()

    skip_op = set()          # (row, op) whose remaining rungs are abandoned
    tgen_ts = ""
    t_start = time.time()
    for i, c in enumerate(cells, 1):
        key = (c["row"], c["op"])
        if key in skip_op:
            manifest["cells"].append({"cell": c, "skipped": "DEV_NOT_READY"})
            continue
        if not dev_ready(a.bdf):
            print(f"[dev] NOT READY before {c['row']}.{c['op']} r{c['rung']} "
                  f"-- running the reset ladder")
            if not reset_ladder(a.bdf):
                print("[dev] still not ready after the ladder; abandoning the "
                      "rest of this op", file=sys.stderr)
                skip_op.add(key)
                manifest["cells"].append({"cell": c, "skipped": "DEV_NOT_READY"})
                continue
        r = run_cell(c, out, a.bdf, idle_ok)
        if not tgen_ts:
            m = re.search(r"FPGA image timestamp: (0x[0-9a-fA-F]+)",
                          open(os.path.join(
                              out, "raw",
                              f"{c['row']}.{c['op']}.r{c['rung']}.p{c['rep']}"
                              ".log")).read())
            if m:
                tgen_ts = m.group(1)
                manifest["tgen_timestamp"] = tgen_ts
        el = r.pop("_elapsed")
        fcsv.write(",".join(str(r[k]) for k in CSV_COLUMNS) + "\n")
        fcsv.flush()
        manifest["cells"].append({"cell": c, "rc": r["rc"], "elapsed_s": el,
                                  "gate": r["gate"]})
        done = time.time() - t_start
        print(f"[{i:3d}/{len(cells)}] {c['row']:7s} {c['op']:9s} "
              f"r{c['rung']:<4d} p{c['rep']}  "
              f"{r['achieved_mops']:7.1f} Mops/s {r['gbps']:5.1f} GB/s  "
              f"p1 {r['p1_mops']:6.1f} p0 {r['p0_mops']:6.1f}  "
              f"tx {r['link_util_tx']:.3f} rx {r['link_util_rx']:.3f}  "
              f"{r['gate'] or 'PASS'}  "
              f"[{done / 60:.1f}/{done / 60 / i * len(cells):.0f} min]")
        # The post-cell health check: a wedged generator must not be handed the
        # next, larger rung.
        if not dev_ready(a.bdf):
            print(f"[dev] NOT READY after {c['row']}.{c['op']} r{c['rung']}",
                  file=sys.stderr)
            if not reset_ladder(a.bdf):
                skip_op.add(key)

    fcsv.close()
    manifest["finished_utc"] = datetime.now(timezone.utc).isoformat()
    manifest["elapsed_s"] = time.time() - t_start
    manifest["msr_1a4_after_run"] = msr_read("0x1a4")
    with open(os.path.join(out, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=2)

    if manifest["msr_1a4_after_run"] != msr_1a4:
        print(f"WARNING: MSR 0x1a4 moved from {msr_1a4} to "
              f"{manifest['msr_1a4_after_run']} -- nothing here writes it.",
              file=sys.stderr)

    print(f"[run] {len(cells)} cells in {manifest['elapsed_s'] / 60:.1f} min")

    if not a.no_reduce and os.path.isfile(REDUCER):
        subprocess.run([sys.executable, REDUCER, "--run", out], check=False)

    owner = os.environ.get("SUDO_UID")
    if owner:
        gid = int(os.environ.get("SUDO_GID", owner))
        for root, dirs_, files in os.walk(out):
            for n in dirs_ + files:
                try:
                    os.chown(os.path.join(root, n), int(owner), gid)
                except OSError:
                    pass
        try:
            os.chown(out, int(owner), gid)
        except OSError:
            pass

    print(f"[run] artifacts in {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
