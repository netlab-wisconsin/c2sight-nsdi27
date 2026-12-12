#!/usr/bin/env python3
"""run_d2c_witness.py -- drive one path3breakdown / d2c_witness run.

Design: doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md
        (§3 shapes, §4 matrix and run order, §5 gates, §7 outputs, §9 dangers).
Results: doc/opened_issues/path3_breakdown.md §11.

    python3  run_d2c_witness.py --dry-run          # plan + every command, touches nothing
    sudo python3 run_d2c_witness.py --phase 0      # ds §4: --dry-run every cell through the binary
    sudo python3 run_d2c_witness.py                # Set A, 12 cells x 3 reps + AMB
    sudo python3 run_d2c_witness.py --sets B,C     # the sign-inferred CHA sets, after A
    python3  reduce_d2c_witness.py log/path3breakdown/<run_id>

THE QUESTION (ds §1).  `path3_breakdown.md` §5's surviving hypothesis H5
says a host read receives its data on a DIRECT path and therefore finishes
before the home CHA's entry does, while a device read cannot, because its GO and
its data both come from the home's CXL agent.  On Path 2 that direct path is
already counted (M2M DIRECT2CORE: host 0.995/op, device 0.012/op).  On Path 3
and Path 4 it is not -- the evidence there is the TIME relation between e2e and
TOR residency, which is indirect.  This run reads the counter itself:

    M3UPI  D2C_SENT   (0x2B)  the data arriving over UPI going straight to a core
    M3UPI  D2U_SENT   (0x2A)  the far home's SMI3 asking for the UPI shortcut
    M3UPI  RxC_INSERTS_VN0.BL_RSP / .BL_WB   the data actually crossing UPI
    M2M    D2C / D2U taken, D2C-not-taken-dirstate, IMC_READS.ALL
    UPI    DIRECT_ATTEMPTS.D2C / .D2K        the link layer's second witness

NO NEW C CODE (ds §8).  Every cell is one `bin/cacheline_state_latency` process,
and the whole bracket -- open perf, run, close it at the `CASE case=` marker,
thaw the uncore freeze first -- is d2c_return_path's, reused rather than
re-typed.  The only change over there is an optional `events=` parameter on
`perf_wrap` / `open_perf_window` / `run_windowed` / `run_ambient` and an
optional `who=` on `take_rig_lock`; None keeps the old behaviour exactly and
`tests/unit/test_d2c_return_path.py` stays green.

WHY THE WINDOW CLOSES AT `CASE case=`.  The binary programs the M2M and CHA
boxes itself through PCICFG and leaves the global freeze MSR 0x2ff0 SET on exit;
a `perf stat` spanning the whole process would read garbage.  So the window is
exactly this corner's page build, state construction and timed loop, and the
binary's own PMON replay -- dead weight here, run at the cheapest legal setting
because main.c refuses `--pmon-reps 0` -- happens outside it.  See
run_d2c_return_path.py's module docstring for the full argument.

The rig is a singleton twice over (FPGA + CHA PMON).  This driver refuses to
start while another probe is alive or a rig flock is held, refuses a leaked
0x2f in MSR 0x1a4, re-arms the PCIe BAR, pins governors + uncore, and restores
exactly what it READ.  stdlib only.
"""
import argparse, datetime, importlib.util, json, os, pathlib, socket, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


run = _load(REPO / "python/experiments/d2c_return_path/run_d2c_return_path.py", "d2c_run")
cells = _load(HERE / "d2c_witness_cells.py", "d2c_witness_cells")
red = _load(HERE / "reduce_d2c_witness.py", "reduce_d2c_witness")
_swp = run._swp

# ds §9.11: the box-wide flock plus every experiment lock d2c_return_path
# already checks, plus this experiment's own.  Exclusion is the FLOCK; a
# non-empty .rig.lock is a finished campaign's history, not a live holder.
OWN_LOCK_DIR = "log/path3breakdown"
EXTRA_LOCKS = ["log/rsf_bwlat/.rig.lock", "log/selfload/.rig.lock",
               "log/cha_imc_bottleneck/.rig.lock", "log/host_bw_lat/.rig.lock"]
# The idle bracket is matched to the cell windows it is subtracted from, and a
# cell window is ~1.3 s (ds §3.1).  A window longer than this is a cell that went
# wrong; matching AMB to it would waste the same time twice.
AMB_MATCH_MAX_S = 60.0


def die(msg):
    print(msg, file=sys.stderr)
    sys.exit(1)


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default=OWN_LOCK_DIR)
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--sets", default="A",
                    help="ds §3.2 event sets to run, in order (A / A,B,C). "
                         "Set A is the counting set and must pass its gates "
                         "before B / C mean anything (ds §4).")
    ap.add_argument("--cells", default="", help="restrict to these ids, e.g. W1,W3")
    ap.add_argument("--reps", type=int, default=3)               # ds §4
    ap.add_argument("--tests", type=int, default=1000)           # ds §3.1: 1000 x 64
    ap.add_argument("--iters", type=int, default=64)
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--cpu-s0", type=int, default=2)             # never a package's first cpu
    ap.add_argument("--cpu-s1", type=int, default=34)
    ap.add_argument("--op-cpu-s0", type=int, default=4)
    ap.add_argument("--op-cpu-s1", type=int, default=36)
    ap.add_argument("--cosharer-s0", type=int, default=6)
    ap.add_argument("--cosharer-s1", type=int, default=38)
    ap.add_argument("--node-s1", type=int, default=1)
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--timeout", type=int, default=180,
                    help="per-cell wall deadline.  ds §4 budgets 6-8 s a cell, so "
                         "180 is 20x headroom and still short enough that a wedged "
                         "DCOH costs one cell rather than the night (the driver "
                         "holds the box-wide rig lock the whole time).")
    ap.add_argument("--phase", type=lambda s: [int(x) for x in s.split(",")], default=[0, 1],
                    help="0 = dry-run every cell and check its corner name, 1 = measure")
    ap.add_argument("--force", action="store_true", help="re-run cells that already have a window")
    ap.add_argument("--no-reduce", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    # ds §3.3 / project_pmon_perop_census_traps: a CHA MSR read IPIs the
    # package's first CPU, so no timing core may be one.
    for cpu in (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1, a.cosharer_s0, a.cosharer_s1):
        if cpu in (0, 32):
            ap.error(f"cpu {cpu} is a package's first cpu: a CHA MSR read IPIs it")
    # The keeper, the op core and the two_core co-sharer must be three DIFFERENT
    # cores on the socket, or W8 (`S1.S1_M.S1_R`, a diagonal corner) measures the
    # keeper's own L1 hit instead of a Path-1 read.
    if len({a.cpu_s1, a.op_cpu_s1, a.cosharer_s1}) != 3:
        ap.error("--cpu-s1 / --op-cpu-s1 / --cosharer-s1 must be three distinct cores "
                 "(else the diagonal corner W8 measures an L1 hit)")
    if len({a.cpu_s0, a.op_cpu_s0, a.cosharer_s0}) != 3:
        ap.error("--cpu-s0 / --op-cpu-s0 / --cosharer-s0 must be three distinct cores")

    a.sets = [s.strip().upper() for s in a.sets.split(",") if s.strip()]
    for s in a.sets:
        if s not in cells.SETS:
            ap.error(f"unknown event set {s!r}; ds §3.2 defines A, B and C")

    # d2c_return_path.binary_cmd reads these two names.  Every cell in this
    # experiment is a phase-3-shaped cell (perf owns the counters, the binary's
    # own replay is dead weight), so --tests IS the window length.
    a.phase3_tests = a.tests
    a.pmon_reps, a.cha_pin, a.cha_bucket = 1, -1, 0
    return a


def cell_list(a):
    sel = [c.strip() for c in a.cells.split(",") if c.strip()]
    order = {cid: i for i, cid in enumerate(cells.RUN_ORDER)}
    out = [cells.cell(cid) for cid in cells.RUN_ORDER if not sel or cid in sel]
    if not out:
        die(f"no cells selected from {cells.RUN_ORDER}")
    out.sort(key=lambda c: order[c["id"]])
    return out


# ── phase 0: prove every corner string before spending rig time ─────────────
def phase0(a, run_dir, cl):
    """ds §4 order note.  `--dry-run` every cell and check the corner the binary
    plans against the one this driver built.  A typo here would otherwise be
    found only in the results doc, after the rig time is spent."""
    lines, bad = [], []
    for cell in cl:
        cmd = run.binary_cmd(a, cell, run_dir / "raw" / "phase0", phase3=True) + ["--dry-run"]
        p = subprocess.run(cmd, capture_output=True, text=True)
        lines += [f"$ {' '.join(cmd)}", p.stdout.rstrip() or p.stderr.rstrip(), ""]
        # the binary's own name drops the device hint, so compare on the stem
        want = cells.corner_of(cell).split("-", 1)[0]
        got, samples = "", 0
        for ln in p.stdout.splitlines():
            if ln.startswith("PLAN case="):
                got = ln.split("=", 1)[1].split()[0]
            if ln.startswith("PLAN samples="):
                samples = int(ln.split("=", 1)[1].split()[0])
        if p.returncode != 0:
            bad.append(f"{cell['id']}: binary refused the corner (rc={p.returncode})")
        if got != want:
            bad.append(f"{cell['id']}: driver says {want!r}, binary says {got!r}")
        # ds §5 G2 wants >= 64 000 timed ops in the window; the binary tells us
        # up front how many it plans, so a too-short window is caught here.
        if samples < 64000:
            bad.append(f"{cell['id']}: only {samples} planned timed ops (ds §5 G2 wants >= 64000)")
    txt = "\n".join(lines)
    if bad:
        txt += "\nPHASE 0 MISMATCH:\n  " + "\n  ".join(bad) + "\n"
    (run_dir / "phase0_dryrun.txt").write_text(txt + "\n")
    print(txt)
    if bad:
        die("REFUSED: phase 0 disagreed with the plan (see above)")
    return txt


# ── one measured cell ───────────────────────────────────────────────────────
def run_cell(a, man, save, cell, set_id, rep, run_dir):
    cid = cell["id"]
    out = run_dir / "raw" / set_id / cid / f"r{rep}"
    out.mkdir(parents=True, exist_ok=True)
    meta_p = out / "meta.json"
    if meta_p.exists() and not a.force:
        try:
            if (json.loads(meta_p.read_text()).get("ops") or 0) > 0:
                print(f"    [{set_id} {cid} r{rep}] done, skipped", flush=True)
                return 0
        except ValueError:
            pass
    ev = cells.perf_events(set_id)
    inner = run.binary_cmd(a, cell, out, phase3=True)
    t0 = time.time()
    rc, kept, win = run.run_windowed(a, inner, out, events=ev)
    wall = time.time() - t0
    marks = [l for l in kept.splitlines() if l.startswith(_swp.MARKER_PREFIXES)]
    (out / "markers.txt").write_text("\n".join(marks) + "\n")

    # The divisor for every per-op column is the TIMED sample count the binary
    # itself reports on the CASE line -- not tests*iters, which is what was
    # ASKED for.  The window also holds the page build and the state
    # construction (ds §10.1), which is why some columns land above 1.
    ops, med = 0, None
    for l in kept.splitlines():
        if l.startswith("CASE case=") and " samples=" in l:
            ops = int(l.split(" samples=")[1].split()[0])
            if " median_ns=" in l:
                med = float(l.split(" median_ns=")[1].split()[0])
    meta_p.write_text(json.dumps(
        {"ops": ops, "window_s": round(win or wall, 3), "process_s": round(wall, 3),
         "kind": "cell", "set": set_id, "cell": cid, "rep": rep, "rc": rc,
         "corner": cells.corner_of(cell), "probe": cell["probe"], "path": cell["path"],
         "case_median_ns": med, "perf_events": ev}, indent=1))
    # rev 2 (ds §11.13): a matched-length idle bracket IMMEDIATELY after this
    # cell, in this cell's own directory.  The v1 run took one bracket per rep,
    # after all twelve cells, and the machine drifted 9.4 -> 5.0 -> 1.8 per op
    # inside a single rep -- an ambient measured a minute away is not this
    # cell's ambient.  This one is seconds away and exactly as long.
    if rc == 0 and win and win <= AMB_MATCH_MAX_S:
        amb_dir = out / "amb"                 # its own directory, so the shared
        amb_dir.mkdir(exist_ok=True)          # open_perf_window needs no new knob
        perf = run.open_perf_window(a, amb_dir, events=ev)
        t1 = time.time()
        time.sleep(win)
        run.close_perf_window(perf)
        meta = json.loads(meta_p.read_text())
        meta["amb_window_s"] = round(time.time() - t1, 3)
        meta_p.write_text(json.dumps(meta, indent=1))

    man["rc"].setdefault(f"{set_id}/{cid}", {})[f"r{rep}"] = rc
    man.setdefault("seconds", {}).setdefault(f"{set_id}/{cid}", {})[f"r{rep}"] = round(wall)
    save()
    print(f"    [{set_id} {cid} r{rep}] rc={rc} {round(wall)} s "
          f"(perf window {(win or 0):.2f} s, {ops} timed ops, median {med} ns)", flush=True)
    return rc


def main(argv=None):
    a = parse_args(argv)
    cl = cell_list(a)
    run_id = a.run_id or datetime.datetime.now().strftime("%Y%m%d_%H%M")
    run_dir = pathlib.Path(a.out_dir) / run_id

    if a.dry_run:
        plan = {"run_dir": str(run_dir), "sets": a.sets, "reps": a.reps,
                "cells": [c["id"] for c in cl], "run_order": cells.RUN_ORDER,
                "tests": a.tests, "iters": a.iters,
                "planned_timed_ops_per_window": a.tests * a.iters}
        print(json.dumps(plan, indent=1))
        for set_id in a.sets:
            print(f"\n== set {set_id}: {len(cells.SETS[set_id])} labels ==")
            print(f"  perf -e {cells.perf_events(set_id)}")
            for cell in cl:
                inner = run.binary_cmd(a, cell, run_dir / "raw" / set_id / cell["id"] / "r1",
                                       phase3=True)
                print("  " + " ".join(run.perf_wrap(
                    run_dir / "raw" / set_id / cell["id"] / "r1/perf.csv", inner,
                    events=cells.perf_events(set_id))))
        return 0

    if os.geteuid() != 0:
        die("needs root (sudo python3 run_d2c_witness.py ...)")
    os.chdir(REPO)
    run_dir.mkdir(parents=True, exist_ok=True)

    # ds §9.11: the shared refusals first, then this experiment's own locks.
    rig = run.rig_check(a)
    for l in EXTRA_LOCKS:            # never this experiment's own lock file
        if os.path.exists(l) and subprocess.run(["flock", "-n", l, "true"]).returncode != 0:
            die(f"REFUSED: rig lock {l} is held ({open(l).read().strip() or 'flock'})")
    rig_fd, rig_hist = run.take_rig_lock(run_id, who="path3breakdown/d2c_witness")
    rig["rig_lock"] = run.RIG_LOCK
    rig["rig_lock_history_when_taken"] = rig_hist.splitlines()
    rig["locks_checked"] = rig.get("locks_checked", []) + EXTRA_LOCKS
    lock = pathlib.Path(a.out_dir) / ".rig.lock"
    lock.write_text(f"pid={os.getpid()} who=path3breakdown/d2c_witness run={run_id} "
                    f"start={datetime.datetime.now().isoformat()}\n")

    perf_v = subprocess.run(["perf", "--version"], capture_output=True, text=True).stdout.strip()
    # `git_sha` names the last COMMIT.  This experiment's own code is very likely
    # uncommitted when it first runs, so the sha alone would point a reader at a
    # tree that does not contain it.  Record the dirty state beside it.
    dirty = subprocess.run(["git", "status", "--porcelain", "--untracked-files=normal",
                            "python/experiments/path3breakdown", "python/experiments/d2c_return_path",
                            "tests/unit/test_path3breakdown.py",
                            "doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md"],
                           capture_output=True, text=True).stdout.strip().splitlines()
    man = dict(run_id=run_id, argv=sys.argv, args=vars(a), hostname=socket.gethostname(),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True,
                                      text=True).stdout.strip(),
               start=datetime.datetime.now().isoformat(),
               git_dirty=dirty, git_dirty_n=len(dirty),
               design="doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md",
               schema_version=1,
               cells=cl, run_order=cells.RUN_ORDER, sets=a.sets,
               event_sets={s: cells.SETS[s] for s in a.sets},
               perf_events={s: cells.perf_events(s) for s in a.sets},
               perf_version=perf_v, bdf=a.bdf, rig=rig, rc={})

    # A `--sets B` re-run writes into an EXISTING run directory; a plain
    # overwrite would throw away Set A's provenance, so carry the previous
    # manifest's per-cell rc/seconds forward and keep the old one beside it.
    mpath = run_dir / "manifest.json"
    if mpath.exists():
        try:
            prev = json.loads(mpath.read_text())
        except ValueError:
            prev = {}
        for key in ("rc", "seconds"):
            merged = dict(prev.get(key) or {})
            merged.update(man.get(key) or {})
            man[key] = merged
        man["superseded"] = (prev.pop("superseded", []) or []) + [prev]

    def save():
        mpath.write_text(json.dumps(man, indent=1, default=str))
    save()

    timing_cpus = (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1, a.cosharer_s0, a.cosharer_s1)
    prev_gov = _swp.pin_governors(timing_cpus)
    prev_unc = _swp.pin_uncore((a.cpu_s0, a.cpu_s1))
    man["uncore_0x620"] = {"as_found": {str(k): hex(v) for k, v in prev_unc.items()}}
    _swp.warm_cpus(timing_cpus)
    man["uncore_0x620"]["pinned"] = {
        str(n): subprocess.run(["rdmsr", "-p", str(n), "0x620"],
                               capture_output=True, text=True).stdout.strip()
        for n in sorted(prev_unc)}
    save()

    dev_fail = 0
    try:
        if 0 in a.phase:
            print("== phase 0: dry-run every cell, check its corner name ==", flush=True)
            phase0(a, run_dir, cl)

        if 1 in a.phase:
            for set_id in a.sets:
                print(f"== set {set_id}: {len(cl)} cells x {a.reps} reps ==", flush=True)
                for rep in range(1, a.reps + 1):
                    secs = 0.0
                    # ds §4: the WHOLE round is repeated, not one cell three
                    # times -- a per-cell repeat would hide a slow drift in the
                    # machine behind three adjacent samples.
                    for cell in cl:
                        rc = run_cell(a, man, save, cell, set_id, rep, run_dir)
                        mp = run_dir / "raw" / set_id / cell["id"] / f"r{rep}" / "meta.json"
                        if mp.exists():
                            try:
                                w = json.loads(mp.read_text()).get("window_s") or 0.0
                            except ValueError:
                                w = 0.0
                            # only a window that finished inside the ds §4 budget
                            # sets the idle bracket's length: a runaway cell must
                            # not also make the AMB bracket run for an hour.
                            if w <= AMB_MATCH_MAX_S:
                                secs = max(secs, w)
                        if rc != 0 and cell["op_node"] == "CXL":
                            dev_fail += 1
                            if dev_fail >= 2:
                                die("STOP: two consecutive device-cell failures (ds §9.4)")
                            _swp.reset_tgen(a)
                        elif rc == 0:
                            dev_fail = 0
                    # ds §5 G3: the idle bracket must be the SAME LENGTH as the
                    # windows it is subtracted from, or the subtraction is not one.
                    if secs:
                        run.run_ambient(a, man, save, rep, run_dir, secs,
                                        sub=set_id, events=cells.perf_events(set_id))
    finally:
        _swp.restore_uncore(prev_unc)
        _swp.restore_governors(prev_gov)
        run.clear_freeze(a)          # ds §9.10: never leave the uncore frozen
        man.setdefault("uncore_0x620", {})["restored"] = {
            str(n): subprocess.run(["rdmsr", "-p", str(n), "0x620"],
                                   capture_output=True, text=True).stdout.strip()
            for n in sorted(prev_unc)}
        man["msr_1a4_after_run"] = sorted(set(subprocess.run(
            ["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()))
        man["freeze_0x2ff0_after_run"] = run.read_freeze(a)
        man["pci_command_after_run"] = subprocess.run(
            ["setpci", "-s", a.bdf, "COMMAND"], capture_output=True, text=True).stdout.strip()
        man["end"] = datetime.datetime.now().isoformat()
        save()
        lock.unlink(missing_ok=True)
        os.close(rig_fd)
    if not a.no_reduce:
        red.reduce(run_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
