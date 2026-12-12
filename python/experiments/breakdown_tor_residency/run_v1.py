#!/usr/bin/env python3
"""run_v1.py — drive one breakdown_tor_residency run.

Design: doc/specs/2026-09-03-breakdown-tor-residency-ds.zh.md (§3 roles, §4
matrix and order, §5 instruments and gates, §7 outputs, §9 dangers).
Results: doc/opened_issues/breakdown_tor_residency/README.md.

    sudo python3 run_v1.py --pilot            # ds §4.2 Phase 1: 3 cells, 1 rep
    sudo python3 run_v1.py                    # ds §4.2 Phase 2: the matrix
    python3 run_v1.py --dry-run               # plan + every command, touches nothing
    python3 reduce_v1.py log/breakdown_tor_residency/<run_id>   # reduce only

Every cell is one bin/cacheline_state_latency invocation, and every cell is a
bar on one of the two latency-breakdown figures (doc/writing/plots/path1/
breakdown, doc/writing/plots/path2/breakdown) -- ONE run, ONE CHA, ONE pinned
uncore, so the 28 residencies are comparable to each other.  The rig is a
singleton twice over (FPGA + CHA PMON): this script refuses to start while any
other probe is alive or any known rig lock is held, refuses a leaked 0x2f in
MSR 0x1a4, re-arms the PCIe BAR, pins governors + uncore for the run and
restores what it READ on exit.  stdlib only.
"""
import argparse, datetime, fcntl, importlib.util, json, os, pathlib, random, socket, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


_swp = _load(REPO / "python/experiments/cacheline_latency/cacheline_state_lat_sweep.py", "csl_sweep")
red = _load(HERE / "reduce_v1.py", "reduce_v1")

# ── the matrix (ds §4.1) ────────────────────────────────────────────────────
# One row per BAR of the two breakdown figures, plus the three differential
# twins.  Fields:
#   id, figure, bar, path, home, start_node, start_state, op_node, op, hint,
#   m_construct, role
# `bar` is the figure's own label, verbatim -- it is the join key back into
# plot_path1_breakdown.py / plot_gdir_lat_breakdown.py's TOR_RES, and into the
# frozen data/*.csv `bar` column.  `figure` is "" for a twin (no bar).
#
# The corner name the binary builds is "<home>.<start_node>_<start_state>.<op>"
# and is unique per row, so it is the run's directory key.
#
# Path 1/3 hold the line in M (--m-construct dram: the GDir arm, which is the
# bar the figure draws).  Path 2/4 are I -- their `start_node` only names the
# core that runs the CLFLUSH, which is why both read S0_I (June-20 / 09-03
# spelling, ds §4.1).
P1, P3 = "path1/breakdown", "path1/breakdown"
P2, P4 = "path2/breakdown", "path2/breakdown"
CELLS = [
    # ── Path 1: home S1, holder S1 M (figure path1, the "Intra/InterD" block)
    (1,  P1, "IntraC R",             1, "S1", "S1", "M", "S1",  "R", None,      "dram", "host read, local M holder"),
    (2,  P1, "IntraC W",             1, "S1", "S1", "M", "S1",  "W", None,      "dram", "host write, local M holder"),
    (3,  P1, "InterD RdShared",      1, "S1", "S1", "M", "CXL", "R", "shared",  "dram", "device read"),
    (4,  P1, "InterD RdOwn",         1, "S1", "S1", "M", "CXL", "R", "owned",   "dram", "device read, owned"),
    (5,  P1, "InterD RdOwnNoData",   1, "S1", "S1", "M", "CXL", "W", "owned",   "dram", "device write, owned"),
    (6,  P1, "InterD WOWrInvF",      1, "S1", "S1", "M", "CXL", "W", "nc",      "dram", "device write, nc"),
    (7,  P1, "InterD ItoMWr",        1, "S1", "S1", "M", "CXL", "W", "nc_push", "dram", "device write, nc_push"),
    # ── Path 3: home S1, holder S0 M (figure path1, the "InterC" block)
    (8,  P3, "InterC R",             3, "S1", "S0", "M", "S1",  "R", None,      "dram", "host read, remote M holder"),
    (9,  P3, "InterC W",             3, "S1", "S0", "M", "S1",  "W", None,      "dram", "host write, remote M holder"),
    (10, P3, "InterC/D RdShared",    3, "S1", "S0", "M", "CXL", "R", "shared",  "dram", "device read"),
    (11, P3, "InterC/D RdOwn",       3, "S1", "S0", "M", "CXL", "R", "owned",   "dram", "device read, owned"),
    (12, P3, "InterC/D RdOwnNoData", 3, "S1", "S0", "M", "CXL", "W", "owned",   "dram", "device write, owned"),
    (13, P3, "InterC/D WOWrInvF",    3, "S1", "S0", "M", "CXL", "W", "nc",      "dram", "device write, nc"),
    (14, P3, "InterC/D ItoMWr",      3, "S1", "S0", "M", "CXL", "W", "nc_push", "dram", "device write, nc_push"),
    # ── Path 2: home S1, nobody holds (figure path2, above the dashed line)
    (15, P2, "IntraC",               2, "S1", "S0", "I", "S1",  "R", None,      "dram", "host read"),
    (16, P2, "IntraC W",             2, "S1", "S0", "I", "S1",  "W", None,      "dram", "host write"),
    (17, P2, "InterD RdShared",      2, "S1", "S0", "I", "CXL", "R", "shared",  "dram", "device read"),
    (18, P2, "InterD RdOwn",         2, "S1", "S0", "I", "CXL", "R", "owned",   "dram", "device read, owned"),
    (19, P2, "InterD RdOwnNoData",   2, "S1", "S0", "I", "CXL", "W", "owned",   "dram", "device write, owned"),
    (20, P2, "InterD WOWrInvF",      2, "S1", "S0", "I", "CXL", "W", "nc",      "dram", "device write, nc"),
    (21, P2, "InterD ItoMWr",        2, "S1", "S0", "I", "CXL", "W", "nc_push", "dram", "device write, nc_push"),
    # ── Path 4: home S0, nobody holds (figure path2, below the dashed line).
    #    These are the NESTED pair: the requester's entry on S1 and the far
    #    home's RRQ entry on S0.
    (22, P4, "InterC",               4, "S0", "S0", "I", "S1",  "R", None,      "dram", "host read, far home"),
    (23, P4, "InterC W",             4, "S0", "S0", "I", "S1",  "W", None,      "dram", "host write, far home"),
    (24, P4, "InterC/D RdShared",    4, "S0", "S0", "I", "CXL", "R", "shared",  "dram", "device read, far home"),
    (25, P4, "InterC/D RdOwn",       4, "S0", "S0", "I", "CXL", "R", "owned",   "dram", "device read, owned"),
    (26, P4, "InterC/D RdOwnNoData", 4, "S0", "S0", "I", "CXL", "W", "owned",   "dram", "device write, owned"),
    (27, P4, "InterC/D WOWrInvF",    4, "S0", "S0", "I", "CXL", "W", "nc",      "dram", "device write, nc"),
    (28, P4, "InterC/D ItoMWr",      4, "S0", "S0", "I", "CXL", "W", "nc_push", "dram", "device write, nc_push"),
    # ── the three differential twins (ds D2).  Only e2e is wanted: they are
    #    the source of the figures' HMC / link / fill segment values, and this
    #    run carries them so a later session can move the WHOLE figure onto it
    #    without going back to June.  No bar, no bracket.
    (29, "",  "twin HMC Lkup",       0, "S1", "CXL", "E", "CXL", "R", "nc",     "dram", "twin: HMC lookup differential"),
    (30, "",  "twin CXL Cross",      0, "S1", "S1",  "S", "CXL", "R", "nc",     "dram", "twin: link differential"),
    (31, "",  "twin HMC Fill",       0, "S1", "S1",  "S", "CXL", "R", "shared", "dram", "twin: HMC fill differential"),
    # ── the RdCurr bars (added 2026-09-16, ds §11).  The breakdown figures
    #    grew an `nc` read bar on 2026-09-07, after the 09-03 campaign, so no
    #    run above measured it.  Select with --cells 32-35; the default 1-31
    #    matrix is unchanged.
    (32, P1, "InterD RdCurr",        1, "S1", "S1", "M", "CXL", "R", "nc",      "dram", "device read, nc"),
    (33, P3, "InterC/D RdCurr",      3, "S1", "S0", "M", "CXL", "R", "nc",      "dram", "device read, nc"),
    (34, P2, "InterD RdCurr",        2, "S1", "S0", "I", "CXL", "R", "nc",      "dram", "device read, nc"),
    (35, P4, "InterC/D RdCurr",      4, "S0", "S0", "I", "CXL", "R", "nc",      "dram", "device read, nc, far home"),
]
# ds §4.2 Phase 1: the three pilot cells, in the order the ds asks them.
PILOT = [1, 22, 27]

# comm is 15 bytes: every name below is what `ps`/pgrep -x actually see
PROBES = ["cacheline_state", "hitme_s1_batch_", "hitme_bwlat_pro", "home_interf_pro", "device_bw_lat_p",
          "host_bw_lat_pro", "hitme_warm_col", "imc_pa_map_pro", "coh_runner", "bw_run", "walker_probe",
          "dram_bwlat_prob", "cha_imc_bottlen"]
# THE BOX-WIDE LOCK IS `log/gdir_bw_lat/.rig.lock`, AND ITS EXCLUSION IS flock,
# NOT ITS CONTENT.  Every shell campaign driver in this repo (`run_sfb_v2.sh`,
# `run_assoc.sh`, `run_sfb_mixres.sh`, `run_tracked_2x2.sh` …) holds an flock on
# that one path for the life of the run and APPENDS a line to it; nothing ever
# truncates it.  So a non-empty file means "a campaign ran here once", which is
# true forever after the first one — the inherited `getsize() > 0` test in
# run_fwd_hitme.py reads that history as a live holder and refuses every run
# from then on (measured 2026-09-03: a 12-hour-old five-line log, no process,
# no fd, flock free).  This driver therefore does what the shell drivers do:
# takes the same flock, non-blocking, and HOLDS it for the whole run, so a
# concurrent campaign blocks us and we block it.  The other locks are
# per-experiment and are only advisory here.
RIG_LOCK = "log/gdir_bw_lat/.rig.lock"
LOCKS = ["log/hitme_bwlat/.rig.lock", "log/home_interference/.rig.lock",
         "log/hitme_bwlat_s1_batch/.rig.lock", "log/fwd_hitme_breakdown/.rig.lock"]


def corner_of(c):
    """The binary's own five-axis name, which is also this cell's directory."""
    _, _, _, _, home, sn, ss, on, op, hint, _, _ = c
    tail = f"{on}_{op}" + (f"-{hint}" if hint else "")
    return f"{home}.{sn}_{ss}.{tail}"


def cell_key(c):
    return corner_of(c)


def order_for_rep(cells, rep, seed):
    """ds §4.2 Phase 2: rep-internal order is random, the seed is in the
    manifest.  Nothing is blocked together -- unlike fwd_hitme there is no
    within-corner pair that must stay adjacent, and full randomisation is the
    stronger control against slow drift over the run's ~10 minutes."""
    out = list(cells)
    random.Random(seed * 1000 + rep).shuffle(out)
    return out


def _cells_arg(s):
    out = []
    for part in s.split(","):
        if "-" in part:
            a, b = part.split("-"); out += list(range(int(a), int(b) + 1))
        else:
            out.append(int(part))
    return out


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default="log/breakdown_tor_residency")
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--cells", type=_cells_arg, default=_cells_arg("1-31"))
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--tests", type=int, default=16)          # ds §3: 16 x 64 timed ops
    ap.add_argument("--iters", type=int, default=64)
    ap.add_argument("--pmon-reps", type=int, default=30)      # ds §3
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--cha-pin", type=int, default=15)        # ds D1: one CHA for the whole matrix
    ap.add_argument("--cha-bucket", type=int, default=16)
    ap.add_argument("--cpu-s0", type=int, default=2)          # ds §3: never cpu 0 / cpu 32
    ap.add_argument("--cpu-s1", type=int, default=34)
    ap.add_argument("--op-cpu-s0", type=int, default=4)
    ap.add_argument("--op-cpu-s1", type=int, default=36)
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--timeout", type=int, default=1800)
    ap.add_argument("--pmon-raw", action="store_true",
                    help="ds §4.2 Phase 1 branch (a): RAW totals, no IDLE arm, for the diagonal corners")
    ap.add_argument("--pmon-idle", choices=("spin", "matched"), default="spin",
                    help="matched = give a DEVICE cell an IDLE arm. main.c forces WORK-only for a "
                         "device op unless this is set, which is why a Path-4 device bar's far-home "
                         "RRQ column carries ambient traffic and is not quotable; `matched` spins the "
                         "IDLE window for the WORK window's MEASURED duration so the subtraction has "
                         "something to subtract. Duration-matching does NOT fix the core-side ambient "
                         "(the WORK arm's MMIO poll loop issues iA requests a _mm_pause spin does "
                         "not), so it helps the RRQ/PRQ columns and can make the IA column worse.")
    ap.add_argument("--pilot", action="store_true", help="ds §4.2 Phase 1: cells 1/22/27, 1 rep")
    ap.add_argument("--smoke", action="store_true", help="cells 1+22, 1 rep, 8 tests, 2 pmon reps")
    ap.add_argument("--force", action="store_true", help="re-run cells that already have a DONE result.rpt")
    ap.add_argument("--no-reduce", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    if a.pilot:
        a.reps = 1
        if a.cells == _cells_arg("1-31"): a.cells = list(PILOT)
    if a.smoke:
        a.reps, a.tests, a.pmon_reps = 1, min(a.tests, 8), min(a.pmon_reps, 2)
        if a.cells == _cells_arg("1-31"): a.cells = [1, 22]
    for cpu in (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1):
        if cpu in (0, 32):
            ap.error(f"cpu {cpu} is a package's first cpu: CHA MSR reads IPI it (ds §3, §9.7)")
    if a.op_cpu_s1 == a.cpu_s1 or a.op_cpu_s0 == a.cpu_s0:
        ap.error("the op core must differ from that socket's keeper core, or a diagonal "
                 "corner (Path 1) measures the keeper's own hit (ds §3)")
    return a


def binary_cmd(a, c, out_dir):
    _, _, _, _, home, sn, ss, on, op, hint, mc, _ = c
    cmd = ["sudo", os.path.join(a.bin_dir, "cacheline_state_latency"),
           "--home", home, "--start-node", sn, "--start-state", ss, "--op-node", on, "--op", op,
           "--tests", str(a.tests), "--iters", str(a.iters), "--seed", str(a.seed),
           "--pmon-reps", str(a.pmon_reps), "--cpu-s0", str(a.cpu_s0), "--cpu-s1", str(a.cpu_s1),
           "--pmon-cha-calib", "--cha-pin", str(a.cha_pin), "--cha-bucket", str(a.cha_bucket),
           "--sweep-mode", "scan", "--prefetch", "off", "--freq-pin", "on", "--s-construct", "two_core",
           "--bdf", a.bdf, "--out-dir", str(out_dir)]
    if ss == "M":
        cmd += ["--m-construct", mc]
    if on == "S1": cmd += ["--op-cpu", str(a.op_cpu_s1)]
    if on == "S0": cmd += ["--op-cpu", str(a.op_cpu_s0)]
    if on == "CXL" and op == "R": cmd += ["--dev-rd-hint", hint]
    if on == "CXL" and op == "W": cmd += ["--dev-wr-hint", hint]
    if a.pmon_raw: cmd += ["--pmon-raw"]
    if a.pmon_idle != "spin": cmd += ["--pmon-idle", a.pmon_idle]
    return cmd


def die(msg):
    print(msg, file=sys.stderr); sys.exit(1)


def take_rig_lock(run_id):
    """Take the box-wide flock and keep the fd for the life of the process.
    Returns (fd, stale_text) or dies.  The fd is deliberately leaked into the
    caller: closing it releases the lock, and the kernel releases it even on
    SIGKILL, which is the property the shell drivers rely on."""
    os.makedirs(os.path.dirname(RIG_LOCK), exist_ok=True)
    # O_APPEND, not a bare O_RDWR: this file is a SHARED, append-only log that
    # other sessions' campaigns write into. Opening it read-write leaves the
    # offset at 0, and the note below then lands on top of somebody else's
    # first line -- which is exactly what happened on 2026-09-03 18:42 and cost
    # one line of session 9534e9bf's history (restored by hand).
    fd = os.open(RIG_LOCK, os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        die(f"REFUSED: another campaign holds the box-wide rig lock {RIG_LOCK}\n"
            f"  {open(RIG_LOCK).read().strip()}")
    prev = open(RIG_LOCK).read().strip()
    if prev:
        print(f"[rig] {RIG_LOCK} carries {len(prev.splitlines())} line(s) of history and its "
              f"flock was FREE -- that is a finished campaign, not a holder. Last line:\n"
              f"      {prev.splitlines()[-1]}", flush=True)
    os.write(fd, f"claude breakdown_tor_residency: run={run_id}, "
                 f"{datetime.datetime.now(datetime.timezone.utc).isoformat()}\n".encode())
    return fd, prev


def rig_check(a):
    """ds §9: refuse rather than share the rig."""
    for p in PROBES:
        if subprocess.run(["pgrep", "-x", p], capture_output=True).returncode == 0:
            die(f"REFUSED: {p} is running -- it owns the CHA PMON and/or the FPGA")
    for l in LOCKS:
        if os.path.exists(l) and subprocess.run(["flock", "-n", l, "true"]).returncode != 0:
            die(f"REFUSED: rig lock {l} is held ({open(l).read().strip() or 'flock'})")
    msr = subprocess.run(["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()
    if "2f" in msr:
        die("REFUSED: MSR 0x1a4 reads 0x2f on some core -- a killed run left the prefetchers off.\n"
            "  for c in $(seq 0 127); do [ \"$(sudo rdmsr -p $c 0x1a4)\" = 2f ] && sudo wrmsr -p $c 0x1a4 0x20; done")
    _swp.enable_bar(a.bdf)
    cmdv = subprocess.run(["setpci", "-s", a.bdf, "COMMAND"], capture_output=True, text=True).stdout.strip()
    boot = pathlib.Path("/proc/sys/kernel/random/boot_id").read_text().strip()
    return {"msr_1a4_before_run": sorted(set(msr)), "pci_command_after_enable": cmdv,
            "boot_id": boot, "probes_checked": PROBES, "locks_checked": LOCKS}


def main(argv=None):
    a = parse_args(argv)
    cells = [c for c in CELLS if c[0] in a.cells]
    if not cells: die("no cells selected")
    tag = "_pilot" if a.pilot else ("_smoke" if a.smoke else "")
    run_id = a.run_id or (datetime.datetime.now().strftime("%Y%m%d_%H%M") + tag)
    run_dir = pathlib.Path(a.out_dir) / run_id
    order = {f"r{rep}": [cell_key(c) for c in order_for_rep(cells, rep, a.seed)]
             for rep in range(1, a.reps + 1)}
    if a.dry_run:
        print(json.dumps({"run_dir": str(run_dir), "cells": len(cells), "order": order}, indent=1))
        for rep in range(1, a.reps + 1):
            for c in order_for_rep(cells, rep, a.seed):
                print(" ".join(binary_cmd(a, c, run_dir / "raw" / cell_key(c) / f"r{rep}")))
        return 0
    if os.geteuid() != 0: die("needs root (sudo python3 run_v1.py ...)")
    os.chdir(REPO)
    run_dir.mkdir(parents=True, exist_ok=True)
    rig = rig_check(a)
    rig_fd, rig_lock_history = take_rig_lock(run_id)
    rig["rig_lock"] = RIG_LOCK
    rig["rig_lock_history_when_taken"] = rig_lock_history.splitlines()
    lock = pathlib.Path(a.out_dir) / ".rig.lock"
    lock.write_text(f"pid={os.getpid()} who=breakdown_tor_residency run={run_id} "
                    f"start={datetime.datetime.now().isoformat()}\n")
    man = dict(run_id=run_id, argv=sys.argv, args=vars(a), hostname=socket.gethostname(),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip(),
               start=datetime.datetime.now().isoformat(),
               cells=[list(c) for c in cells], order=order, seed=a.seed,
               cpu_s0=a.cpu_s0, cpu_s1=a.cpu_s1, op_cpu_s0=a.op_cpu_s0, op_cpu_s1=a.op_cpu_s1,
               cha_pin=a.cha_pin, cha_bucket=a.cha_bucket, pmon_reps=a.pmon_reps,
               rig=rig, rc={})
    def save(): (run_dir / "manifest.json").write_text(json.dumps(man, indent=1))
    save()
    timing_cpus = (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1)
    prev_gov = _swp.pin_governors(timing_cpus)
    prev_unc = _swp.pin_uncore((a.cpu_s0, a.cpu_s1))
    man["uncore_0x620"] = {"as_found": {str(k): hex(v) for k, v in prev_unc.items()}}
    _swp.warm_cpus(timing_cpus)
    man["uncore_0x620"]["pinned"] = {
        str(n): subprocess.run(["rdmsr", "-p", str(n), "0x620"], capture_output=True, text=True).stdout.strip()
        for n in sorted(prev_unc)}
    save()
    dev_fail = 0
    try:
        for rep in range(1, a.reps + 1):
            for idx, c in enumerate(order_for_rep(cells, rep, a.seed)):
                key = cell_key(c); out = run_dir / "raw" / key / f"r{rep}"
                out.mkdir(parents=True, exist_ok=True)
                rpt = out / "result.rpt"
                if rpt.exists() and "DONE" in rpt.read_text(errors="replace") and not a.force:
                    print(f"[r{rep} {idx+1}/{len(cells)}] {key} done, skipped", flush=True); continue
                print(f"[r{rep} {idx+1}/{len(cells)}] {key} ...", flush=True); t0 = time.time()
                rc, kept = _swp.stream_subprocess(binary_cmd(a, c, out), str(out / "run.log"), a.timeout, False)
                marks = [l for l in kept.splitlines() if l.startswith(_swp.MARKER_PREFIXES)]
                (out / "markers.txt").write_text("\n".join(marks) + "\n")
                man["rc"].setdefault(key, {})[f"r{rep}"] = rc
                man.setdefault("seconds", {}).setdefault(key, {})[f"r{rep}"] = round(time.time() - t0)
                save()
                print(f"    rc={rc} {round(time.time()-t0)} s", flush=True)
                if rc != 0 and c[7] == "CXL":
                    # ds §9.2: the reset ladder, then carry on -- but two device
                    # cells in a row failing means the DCOH is wedged, and every
                    # further cell would just be a slower way to say so.
                    dev_fail += 1
                    if dev_fail >= 2:
                        print("STOP: two consecutive device-cell failures (ds §9.2)", flush=True)
                        raise SystemExit(2)
                    _swp.reset_tgen(a)
                elif rc == 0:
                    dev_fail = 0
    finally:
        _swp.restore_uncore(prev_unc); _swp.restore_governors(prev_gov)
        man.setdefault("uncore_0x620", {})["restored"] = {
            str(n): subprocess.run(["rdmsr", "-p", str(n), "0x620"], capture_output=True, text=True).stdout.strip()
            for n in sorted(prev_unc)}
        man["msr_1a4_after_run"] = sorted(set(subprocess.run(
            ["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()))
        man["end"] = datetime.datetime.now().isoformat(); save()
        lock.unlink(missing_ok=True)
        os.close(rig_fd)          # releases the box-wide flock
    if not a.no_reduce:
        red.reduce(run_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
