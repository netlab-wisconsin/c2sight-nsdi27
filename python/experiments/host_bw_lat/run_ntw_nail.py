#!/usr/bin/env python3
"""ntw_nail -- nail the legs of the two host NT W breakdown bars.

Design spec (methodology authority): doc/specs/2026-09-05-ntw-nail-ds.zh.md
Results doc:                        doc/opened_issues/ntw_breakdown.md (section 9)

Four questions, one unloaded rung (N = 0), one `bin/host_bw_lat_probe` run per
cell (ds section 4):

  A  Path 2 (S1 core -> S1 DRAM): nt / rd / wb  x  {class, snoop, dir, rs_ipq}
     x  peer {none, hold, stale}                                   36 cells
  B  Path 4 (S1 core -> S0 DRAM): nt / rd / wb  x  {class, snoop, dir,
     torq_remote, torq_wbq}  x  peer {none, hold}                  30 cells
  C  Path 4, the UPI flit counts: nt / rd / wb  x  occ + --upi-set upi_flits
                                                                    3 cells
  D  Path 2, the L2-FIT hold arm (added after the first campaign, ds s4):
     nt  x  {class, rs_ipq, snoop}  x  peer {none, hold}, --family-m 13
     (8192 lines = 512 KiB, inside the peer's 2 MiB L2)             6 cells
  E  Path 4, the same on the far home: nt  x  {class, torq_remote,
     torq_wbq}  x  peer {none, hold}, --family-m 13                 6 cells

The PEER (ds section 2) is a thread on socket 0 (cpu 4) that re-touches the
probe's family during the press_only + co_run windows -- `hold` keeps a copy
there, `stale` reads and CLFLUSHOPTs so the home's directory says A with no
copy behind it.  delta_p50 = co_run - solo is its effect on the probe.

THE RIG IS SHARED (ds section 9 item 1).  The box has one rig; this runner
waits for the shared flock and for a tenant census to be clear before it
touches anything, and it never kills a tenant.  Machine state (MSR 0x1a4 on
every cpu, MSR 0x620 on both sockets) is read before and after the campaign,
written to machine_state.json, and RESTORED to the as-found values (0x20 /
0x817) if a probe left them elsewhere -- the 2026-09-05 witness run did.

    sudo python3 python/experiments/host_bw_lat/run_ntw_nail.py            # all 69
    sudo python3 python/experiments/host_bw_lat/run_ntw_nail.py --arms A   # one arm
    python3 python/experiments/host_bw_lat/run_ntw_nail.py --selftest       # no hardware
    python3 python/experiments/host_bw_lat/run_ntw_nail.py --dry-run        # print the cells
"""
from __future__ import annotations

import argparse
import csv
import fcntl
import json
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
BIN = os.path.join(REPO, "bin", "host_bw_lat_probe")
LOGDIR = os.path.join(REPO, "log", "host_bw_lat")
DEFAULT_MAP = os.path.join(REPO, "log", "addr_map",
                           "nail_mnode3_final_20260822_034525", "addr_map.txt")
# The SHARED lock, not a per-experiment one: the thing being locked is the box
# (same file as run_selfload_ladder.py, opened in APPEND mode: it is history).
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")

# ps(1) truncates comm to 15 characters; every binary that owns the rig.
RIG_BINS = re.compile(r"^(host_bw_lat_pro|host_hdm_bw_lat|device_bw_lat_p|"
                      r"bw_run|coh_runner|cacheline_state|tgen_test|"
                      r"cha_mesh_probe|tor_residency_p|hitme_warm_cold|"
                      r"home_interf_pro|rsf_ws_bwlat|sfb_probe)")

PEER_CPU = 4          # socket 0, not the OS's cpu 0-2 (ds section 3)
PEER_DEPTH = 4
PRESS_DIR = {"rd": "rd", "nt": "wr", "wb": "wb"}
MEMNODE = {"s1mem": 1, "s0mem": 0}
CLASS = {"rd": "tor_drd", "nt": "tor_wcilf", "wb": "tor_clflush"}
KERNELS = ["nt", "rd", "wb"]
# The L2-fit arms' family clamp: 2^13 lines = 512 KiB on one CHA, a quarter of
# the peer's 2 MiB L2, so a held copy stays in L2 between the probe's visits
# (the first campaign's 2^19 = 32 MiB family let it live there ~5 % of the
# time; socket 0's LLC does not keep remote-homed lines).
FAMILY_M_FIT = 13

# The frozen unloaded p50s this campaign must reproduce on its `none` cells
# (ds section 5, `solo_drift`): 2026-09-03 ladder / 2026-09-05 witness.
FROZEN_P50 = {("s1mem", "nt"): 145.5, ("s1mem", "rd"): 91.5, ("s1mem", "wb"): 93.5,
              ("s0mem", "nt"): 299.5, ("s0mem", "rd"): 154.5, ("s0mem", "wb"): 241.5}


# ------------------------------------------------------------------ cells
def cells(arms):
    """(arm, kernel, group, peer, upi) in the ds section 4 order: the `none`
    cells of an arm first (they reproduce the frozen numbers), then hold,
    then stale; kernel outer, group inner."""
    out = []
    if "A" in arms:
        for peer in ("none", "hold", "stale"):
            for k in KERNELS:
                for g in (CLASS[k], "snoop", "dir", "rs_ipq"):
                    out.append(("A", "s1mem", k, g, peer, "none"))
    if "B" in arms:
        for peer in ("none", "hold"):
            for k in KERNELS:
                for g in (CLASS[k], "snoop", "dir", "torq_remote", "torq_wbq"):
                    out.append(("B", "s0mem", k, g, peer, "none"))
    if "C" in arms:
        for k in KERNELS:
            out.append(("C", "s0mem", k, "occ", "none", "upi_flits"))
    if "D" in arms:
        for peer in ("none", "hold"):
            for g in (CLASS["nt"], "rs_ipq", "snoop"):
                out.append(("D", "s1mem", "nt", g, peer, f"m{FAMILY_M_FIT}"))
    if "E" in arms:
        for peer in ("none", "hold"):
            for g in (CLASS["nt"], "torq_remote", "torq_wbq"):
                out.append(("E", "s0mem", "nt", g, peer, f"m{FAMILY_M_FIT}"))
    return out


def cell_dir(stamp, c):
    arm, mem, k, g, peer, upi = c
    tag = f"{arm}_{mem}_{k}_{g}_{peer}" + ("" if upi == "none" else f"_{upi}")
    return os.path.join(LOGDIR, f"ntw_nail_{stamp}", tag)


def probe_argv(c, out, a):
    """The exact argv for one cell -- the ladder's shape (run_selfload_ladder
    probe_argv) plus the peer and the UPI set where the cell asks for them."""
    arm, mem, k, g, peer, upi = c
    argv = [BIN, "--out-dir", out,
            "--host-node", "1", "--mem-node", str(MEMNODE[mem]),
            "--pressure-dir", PRESS_DIR[k],
            "--threads", "0",
            "--map-in", a.map_in,
            "--probe-cha", a.probe_cha,
            "--reps", str(a.reps),
            "--sample-window-s", a.sample_window_s,
            "--warmup-s", a.warmup_s,
            "--samples", a.samples,
            "--cha-group", g,
            "--stripe-split", "pool", "--ws-per-core", a.ws_per_core]
    if peer != "none":
        argv += ["--peer-touch", str(a.peer_cpu), "--peer-mode", peer,
                 "--peer-depth", str(a.peer_depth)]
    if upi.startswith("m") and upi[1:].isdigit():
        argv += ["--family-m", upi[1:]]          # the L2-fit arms' clamp
    elif upi != "none":
        argv += ["--upi-set", upi]
    return argv


# ------------------------------------------------------------------ rig
def rig_tenants():
    """Every process whose truncated comm is a known rig binary, except us."""
    out = []
    me = os.getpid()
    for pid in os.listdir("/proc"):
        if not pid.isdigit() or int(pid) == me:
            continue
        try:
            comm = open(f"/proc/{pid}/comm").read().strip()
        except OSError:
            continue
        if RIG_BINS.match(comm):
            out.append((int(pid), comm))
    return out


def wait_rig(clear_s=30.0, poll_s=5.0, log=print):
    """Block until no rig binary has been seen for @clear_s seconds."""
    clear = 0.0
    waited = 0.0
    while True:
        t = rig_tenants()
        if t:
            if clear > 0:
                log(f"[rig] busy again after {clear:.0f}s clear: {t}")
            clear = 0.0
        else:
            clear += poll_s
            if clear >= clear_s:
                log(f"[rig] clear for {clear:.0f}s -- taking it")
                return
        time.sleep(poll_s)
        waited += poll_s
        if int(waited) % 300 == 0:
            log(f"[rig] still waiting, {waited:.0f}s; tenants: {t}")


# ------------------------------------------------------------------ MSRs
def rd(cmd):
    return subprocess.run(cmd, capture_output=True, text=True).stdout.strip()


def machine_state():
    """{'msr_1a4': {value: count}, 'msr_620': {'0': v, '32': v}} via rdmsr."""
    st = {}
    vals = rd(["rdmsr", "-a", "0x1a4"]).split()
    st["msr_1a4"] = {v: vals.count(v) for v in sorted(set(vals))}
    st["msr_620"] = {c: rd(["rdmsr", "-p", c, "0x620"]) for c in ("0", "32")}
    return st


AS_FOUND_1A4 = "20"
AS_FOUND_620 = "817"


def restore_machine(state, log=print):
    """Put 0x1a4 / 0x620 back to the as-found values if a probe left them
    elsewhere (ds section 9 items 2-3).  Returns what it wrote."""
    wrote = []
    if set(state["msr_1a4"]) != {AS_FOUND_1A4}:
        vals = rd(["rdmsr", "-a", "0x1a4"]).split()
        for cpu, v in enumerate(vals):
            if v != AS_FOUND_1A4:
                subprocess.run(["wrmsr", "-p", str(cpu), "0x1a4", "0x" + AS_FOUND_1A4])
                wrote.append(f"cpu{cpu} 0x1a4 {v}->{AS_FOUND_1A4}")
    for c, v in state["msr_620"].items():
        if v != AS_FOUND_620:
            subprocess.run(["wrmsr", "-p", c, "0x620", "0x" + AS_FOUND_620])
            wrote.append(f"cpu{c} 0x620 {v}->{AS_FOUND_620}")
    for w in wrote:
        log(f"[machine] restored_by_runner: {w}")
    return wrote


# ------------------------------------------------------------------ main
def main_parser():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--arms", default="ABC", help="subset of A/B/C/D/E (D/E = the L2-fit hold arms)")
    p.add_argument("--stamp", default=time.strftime("%Y%m%d_%H%M%S"))
    p.add_argument("--reps", type=int, default=1)
    p.add_argument("--sample-window-s", default="2")
    p.add_argument("--warmup-s", default="2")
    p.add_argument("--samples", default="16000")
    p.add_argument("--ws-per-core", default="256M")
    p.add_argument("--map-in", default=DEFAULT_MAP)
    p.add_argument("--probe-cha", default="auto")
    p.add_argument("--peer-cpu", type=int, default=PEER_CPU)
    p.add_argument("--peer-depth", type=int, default=PEER_DEPTH)
    p.add_argument("--no-build", action="store_true",
                   help="do not `make host_bw_lat_probe` first")
    p.add_argument("--dry-run", action="store_true", help="print the cells and exit")
    p.add_argument("--selftest", action="store_true")
    return p


def main(argv=None):
    a = main_parser().parse_args(argv)
    if a.selftest:
        return selftest()
    arms = [x for x in a.arms.upper() if x in "ABCDE"]
    cs = cells(arms)
    if a.dry_run:
        for c in cs:
            print(" ".join(probe_argv(c, cell_dir(a.stamp, c), a)))
        print(f"{len(cs)} cells")
        return 0
    if os.geteuid() != 0:
        print("REFUSED: needs root (MMIO, /dev/cpu/*/msr, mlock).", file=sys.stderr)
        return 2
    rdir = os.path.join(LOGDIR, f"ntw_nail_{a.stamp}_runner")
    os.makedirs(rdir, exist_ok=True)
    logf = open(os.path.join(rdir, "stdout.log"), "a")

    def log(msg):
        line = f"{time.strftime('%H:%M:%S')} {msg}"
        print(line, flush=True)
        logf.write(line + "\n"); logf.flush()

    # THE SHARED LOCK, in append mode: the file is a hand-written history of
    # who held the rig and why.  Blocking: we are next in line, we wait.
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)
    lock = open(RIGLOCK, "a")
    log(f"[rig] waiting for {RIGLOCK}")
    fcntl.flock(lock, fcntl.LOCK_EX)
    lock.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S')} ntw_nail {a.stamp} pid {os.getpid()}\n")
    lock.flush()
    wait_rig(log=log)

    if not a.no_build:
        log("[build] make host_bw_lat_probe")
        r = subprocess.run(["make", "-C", REPO, "host_bw_lat_probe"],
                           capture_output=True, text=True)
        logf.write(r.stdout + r.stderr)
        if r.returncode != 0:
            log("[build] FAILED -- see stdout.log"); return 1
    # ONE DRY RUN FIRST: the probe parses and preflights the fullest argv of
    # the campaign (peer + a class group) and touches no hardware, so a flag
    # the binary does not know is found before any cell runs.
    probe_cell = next((c for c in cs if c[4] != "none"), cs[0])
    dry = probe_argv(probe_cell, os.path.join(rdir, "dry_run"), a) + ["--dry-run"]
    r = subprocess.run(dry, capture_output=True, text=True)
    logf.write(r.stdout + r.stderr)
    if r.returncode != 0:
        log(f"[dry-run] FAILED rc={r.returncode}: {(r.stderr or r.stdout).strip()[-400:]}")
        return 1
    log("[dry-run] ok")

    before = machine_state()
    log(f"[machine] before: {before}")
    ms = {"before": before, "as_found": {"msr_1a4": AS_FOUND_1A4, "msr_620": AS_FOUND_620}}
    json.dump(ms, open(os.path.join(rdir, "machine_state.json"), "w"), indent=1)

    rows = []
    t_all = time.time()
    try:
        for i, c in enumerate(cs):
            out = cell_dir(a.stamp, c)
            os.makedirs(out, exist_ok=True)
            argv = probe_argv(c, out, a)
            log(f"[cell {i + 1}/{len(cs)}] {os.path.basename(out)}")
            t0 = time.time()
            with open(out + ".stdout", "w") as so:
                r = subprocess.run(argv, stdout=so, stderr=subprocess.STDOUT)
            dt = time.time() - t0
            # A REFUSED probe exits 0 with an empty result.csv (the exp_finish
            # path), so "rc=0" alone is not "the cell ran": demand a data row.
            rc = r.returncode
            try:
                nrow = sum(1 for _ in open(os.path.join(out, "result.csv"))) - 1
            except OSError:
                nrow = 0
            if rc == 0 and nrow < 1:
                rc = -1
                refused = ""
                try:
                    refused = [l for l in open(out + ".stdout") if "REFUSED" in l][-1].strip()
                except (OSError, IndexError):
                    pass
                log(f"          no result row -- {refused or 'probe wrote nothing'}")
            rows.append(dict(i=i, arm=c[0], mem=c[1], kernel=c[2], group=c[3],
                             peer=c[4], upi=c[5], dir=out, rc=rc,
                             secs=round(dt, 1)))
            log(f"          rc={rc} in {dt:.0f}s")
            with open(os.path.join(rdir, "cells.csv"), "w", newline="") as fh:
                w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
                w.writeheader(); w.writerows(rows)
    finally:
        after = machine_state()
        log(f"[machine] after: {after}")
        ms["after"] = after
        ms["restored_by_runner"] = restore_machine(after, log=log)
        ms["after_restore"] = machine_state()
        json.dump(ms, open(os.path.join(rdir, "machine_state.json"), "w"), indent=1)
        lock.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S')} ntw_nail {a.stamp} done "
                   f"({len(rows)} cells, {time.time() - t_all:.0f}s)\n")
        lock.flush()
        fcntl.flock(lock, fcntl.LOCK_UN)
    bad = [r for r in rows if r["rc"] != 0]
    log(f"[done] {len(rows)} cells, {len(bad)} with rc != 0, {time.time() - t_all:.0f}s")
    log(f"[next] python3 python/experiments/host_bw_lat/reduce_ntw_nail.py --stamp {a.stamp}")
    return 1 if bad else 0


# ------------------------------------------------------------------ selftest
def selftest():
    def check(cond, msg):
        if not cond:
            print("SELFTEST FAIL:", msg); sys.exit(1)
    cs = cells("ABC")
    check(len(cs) == 69, f"69 cells expected, got {len(cs)}")
    de = cells("DE")
    check(len(de) == 12 and all(c[5] == f"m{FAMILY_M_FIT}" for c in de), "D/E: 12 L2-fit cells")
    av = probe_argv(de[1], cell_dir("S", de[1]), main_parser().parse_args(["--stamp", "S"]))
    check(av[av.index("--family-m") + 1] == str(FAMILY_M_FIT) and "--upi-set" not in av, "family clamp argv")
    cs = cs + de
    check(len(cells("A")) == 36 and len(cells("B")) == 30 and len(cells("C")) == 3,
          "arm sizes 36 / 30 / 3")
    check(len(set(cell_dir("S", c) for c in cs)) == 81, "cell dirs unique")
    # the ds order: an arm's `none` cells come before its `hold` cells
    fa = [c for c in cs if c[0] == "A"]
    check(fa[0][4] == "none" and fa[-1][4] == "stale", "A: none first, stale last")
    a = main_parser().parse_args(["--stamp", "S"])
    for c in cs:
        av = probe_argv(c, cell_dir("S", c), a)
        check("--threads" in av and av[av.index("--threads") + 1] == "0", "N = 0 only")
        if c[4] != "none":
            check("--peer-touch" in av and av[av.index("--peer-touch") + 1] == str(PEER_CPU),
                  "peer cpu")
            check(av[av.index("--peer-mode") + 1] == c[4], "peer mode")
        else:
            check("--peer-touch" not in av, "no peer on a none cell")
        if c[5].startswith("m") and c[5][1:].isdigit():
            check(av[av.index("--family-m") + 1] == c[5][1:] and "--upi-set" not in av, "family clamp")
        elif c[5] != "none":
            check(av[av.index("--upi-set") + 1] == "upi_flits", "upi set")
        check(av[av.index("--mem-node") + 1] == str(MEMNODE[c[1]]), "mem node")
        check(av[av.index("--pressure-dir") + 1] == PRESS_DIR[c[2]], "pressure dir")
    check(FROZEN_P50[("s1mem", "nt")] == 145.5, "frozen table")
    check(RIG_BINS.match("host_bw_lat_pro") and RIG_BINS.match("cacheline_state")
          and not RIG_BINS.match("python3"), "rig census regex")
    print("selftest OK: 69 + 12 cells (A 36 / B 30 / C 3 / D 6 / E 6), argv shape, census regex")
    return 0


if __name__ == "__main__":
    sys.exit(main())
