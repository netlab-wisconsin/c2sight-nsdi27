#!/usr/bin/env python3
"""run_smoke.py -- Phase B of tl_smoke: the rig half.

Design: doc/specs/2026-09-08-tl-smoke-ds.zh.md sections 3.1, 3.4, 4.2, 7, 9.
Results: doc/opened_issues/track_less_trace_sim/README.md section 6.1.

    sudo python3 run_smoke.py                       # block A plain + block C
    sudo python3 run_smoke.py --blocks A            # block A only
    python3 run_smoke.py --dry-run                  # the plan and every command

One cell is one `bin/cacheline_state_latency` invocation, with the SAME options
breakdown_tor_residency/run_v1.py uses, so a block-A cell here and the same cell
in log/breakdown_tor_residency/v2_matched_20260903 are the same measurement
(ds section 3.1, gate G5).  Block C adds one new option, `--dev-start-hint`,
which is the only thing that distinguishes the three device ops that all leave
the corner string reading `CXL_I`.

The rig is a singleton twice over (FPGA + CHA PMON).  Every check, the box-wide
flock, the governor/uncore pinning and the restore-what-you-READ rule are
IMPORTED from run_v1.py rather than copied: a second copy of that code is how a
campaign ends up restoring a constant instead of the as-found value.

NOT implemented, and deliberately so -- see the design spec's section 11:
  * the `evict` I-construction arm.  `replay_bucket()` opens EVERY PMON window
    with a CLFLUSH of every bucket line, to reset the device and force a cold
    miss.  An arm whose whole point is "no CLFLUSH" cannot be built on top of
    that without replacing the window opener, which is a new construction the
    ds never specified and nobody has validated.
  * `--bucket-fresh`.  It narrows a blind spot; it answers no question.
  * a new iMC CAS pass.  There already is one (`imc_cas_rd` / `imc_cas_wr` /
    `imc_cas_rd_uf`), and its problem is not that it is missing.

stdlib only.
"""
import argparse
import datetime
import importlib.util
import json
import os
import pathlib
import random
import socket
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[3]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


sys.path.insert(0, str(HERE))
import cells as C                                            # noqa: E402
rv1 = _load(REPO / "python/experiments/breakdown_tor_residency/run_v1.py", "btr_run_v1")
_swp = rv1._swp


def reduce_phase_b(run_dir, bin_="bin/tl_sim", profile=None):
    """The whole offline half, in the run's own directory (execution sheet Task 6).

    reduce_measured -> run_model -> compare --phase B.  The model side is re-run
    rather than copied from a Phase A directory: twelve tl_sim runs take 20 s and
    a run that carries its own model output is one that can be re-read years
    later without chasing which Phase A run it borrowed.
    """
    import compare as CMP
    import reduce_measured as RM
    import run_model as MDL
    run_dir = pathlib.Path(run_dir)
    fm = run_dir / "fingerprint_measured.csv"
    found, missing, n = RM.reduce_run(str(run_dir), str(fm))
    print(f"reduce: {len(found)} cells, {n} rows -> {fm}")
    if missing:
        print(f"  missing: {' '.join(missing)}")
    fmod = run_dir / "fingerprint_model.csv"
    rc = MDL.main(["--out-dir", str(run_dir / "model"), "-o", str(fmod), "--bin", bin_]
                  + (["--profile", profile] if profile else []))
    if rc:
        return rc
    return CMP.main(["--measured", str(fm), "--model", str(fmod),
                     "--out-dir", str(run_dir), "--phase", "B", "--quiet"])


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default="log/track_less_trace_sim")
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--blocks", default="AC", help="which blocks to run: A, C or AC")
    ap.add_argument("--cells", default=None, help="comma-separated cell ids, e.g. A1,C2,CF1")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--tests", type=int, default=16)          # ds section 3.1
    ap.add_argument("--iters", type=int, default=64)
    ap.add_argument("--pmon-reps", type=int, default=30)
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--cha-pin", type=int, default=15)
    ap.add_argument("--cha-bucket", type=int, default=16)
    ap.add_argument("--cpu-s0", type=int, default=2)
    ap.add_argument("--cpu-s1", type=int, default=34)
    ap.add_argument("--op-cpu-s0", type=int, default=4)
    ap.add_argument("--op-cpu-s1", type=int, default=36)
    ap.add_argument("--pmon-idle", choices=("spin", "matched"), default="matched")
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--timeout", type=int, default=1800)
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--reduce-only", metavar="RUN_DIR", default=None,
                    help="skip the rig: reduce + model + compare an existing run directory")
    a = ap.parse_args(argv)
    if a.reduce_only:
        return a
    for cpu in (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1):
        if cpu in (0, 32):
            ap.error(f"cpu {cpu} is a package's first cpu: CHA MSR reads IPI it (ds section 9.7)")
    if a.op_cpu_s0 == a.cpu_s0 or a.op_cpu_s1 == a.cpu_s1:
        ap.error("the op core must differ from that socket's keeper core")
    return a


def select(a):
    keep = set(a.cells.split(",")) if a.cells else None
    out = []
    for c in C.all_cells():
        if keep is not None:
            if c["id"] in keep:
                out.append(c)
            continue
        if c["block"] in a.blocks:
            out.append(c)
    return out


def binary_cmd(a, c, out_dir):
    """One cell's command.  The block-A options are run_v1.py's, verbatim."""
    home, start, opseg = c["corner_axes"].split(".")
    sn, ss = start.rsplit("_", 1)
    on, op = opseg.rsplit("_", 1)
    cmd = ["sudo", os.path.join(a.bin_dir, "cacheline_state_latency"),
           "--home", home, "--start-node", sn, "--start-state", ss,
           "--op-node", on, "--op", op,
           "--tests", str(a.tests), "--iters", str(a.iters), "--seed", str(a.seed),
           "--pmon-reps", str(a.pmon_reps), "--cpu-s0", str(a.cpu_s0), "--cpu-s1", str(a.cpu_s1),
           "--pmon-cha-calib", "--cha-pin", str(a.cha_pin), "--cha-bucket", str(a.cha_bucket),
           "--sweep-mode", "scan", "--prefetch", "off", "--freq-pin", "on",
           "--s-construct", "two_core", "--bdf", a.bdf, "--out-dir", str(out_dir)]
    if on == "S1":
        cmd += ["--op-cpu", str(a.op_cpu_s1)]
    if on == "S0":
        cmd += ["--op-cpu", str(a.op_cpu_s0)]
    if on == "CXL" and op == "R" and c["dev_hint"]:
        cmd += ["--dev-rd-hint", c["dev_hint"]]
    if on == "CXL" and op == "W" and c["dev_hint"]:
        cmd += ["--dev-wr-hint", c["dev_hint"]]
    if c["dev_start_hint"]:
        cmd += ["--dev-start-hint", c["dev_start_hint"]]
    if a.pmon_idle != "spin":
        cmd += ["--pmon-idle", a.pmon_idle]
    return cmd


def order_for_rep(cs, rep, seed):
    out = list(cs)
    random.Random(seed * 1000 + rep).shuffle(out)
    return out


def main(argv=None):
    a = parse_args(argv)
    if a.reduce_only:
        os.chdir(REPO)
        return reduce_phase_b(a.reduce_only)
    cs = select(a)
    if not cs:
        rv1.die("no cells selected")
    run_id = a.run_id or ("smokeB_" + datetime.datetime.now().strftime("%Y%m%d_%H%M"))
    run_dir = pathlib.Path(a.out_dir) / run_id
    order = {f"r{rep}": [c["id"] for c in order_for_rep(cs, rep, a.seed)]
             for rep in range(1, a.reps + 1)}

    if a.dry_run:
        print(json.dumps({"run_dir": str(run_dir), "cells": len(cs), "order": order}, indent=1))
        for rep in range(1, a.reps + 1):
            for c in order_for_rep(cs, rep, a.seed):
                print(" ".join(binary_cmd(a, c, run_dir / "raw" / c["key"] / f"r{rep}")))
        return 0

    if os.geteuid() != 0:
        rv1.die("needs root (sudo python3 run_smoke.py ...)")
    os.chdir(REPO)
    run_dir.mkdir(parents=True, exist_ok=True)
    rig = rv1.rig_check(a)
    rig_fd, rig_hist = rv1.take_rig_lock(run_id)
    rig["rig_lock"] = rv1.RIG_LOCK
    rig["rig_lock_history_when_taken"] = rig_hist.splitlines()
    lock = pathlib.Path(a.out_dir) / ".rig.lock"
    lock.write_text(f"pid={os.getpid()} who=tl_smoke_phaseB run={run_id} "
                    f"start={datetime.datetime.now().isoformat()}\n")

    man = dict(run_id=run_id, phase="B", argv=sys.argv, args=vars(a),
               design_spec="doc/specs/2026-09-08-tl-smoke-ds.zh.md",
               hostname=socket.gethostname(),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True,
                                      text=True).stdout.strip(),
               start=datetime.datetime.now().isoformat(),
               i_arm="plain",
               not_implemented=["evict arm (replay_bucket opens every PMON window with a "
                                "CLFLUSH of the bucket, which an arm named 'no CLFLUSH' "
                                "cannot sit on top of)",
                                "--bucket-fresh", "a second iMC CAS pass (one already exists)"],
               cells=[{k: c[k] for k in ("id", "block", "key", "corner", "corner_axes",
                                         "dev_hint", "dev_start_hint", "flow", "home_sock",
                                         "role", "sf_predict")} for c in cs],
               order=order, rig=rig, rc={}, seconds={}, devseed={})
    def save():
        (run_dir / "manifest.json").write_text(json.dumps(man, indent=1))
    save()

    timing_cpus = (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1)
    prev_gov = _swp.pin_governors(timing_cpus)
    prev_unc = _swp.pin_uncore((a.cpu_s0, a.cpu_s1))
    man["uncore_0x620"] = {"as_found": {str(k): hex(v) for k, v in prev_unc.items()}}
    _swp.warm_cpus(timing_cpus)
    man["uncore_0x620"]["pinned"] = {
        str(n): subprocess.run(["rdmsr", "-p", str(n), "0x620"], capture_output=True,
                               text=True).stdout.strip() for n in sorted(prev_unc)}
    save()

    dev_fail = 0
    try:
        for rep in range(1, a.reps + 1):
            for idx, c in enumerate(order_for_rep(cs, rep, a.seed)):
                # C1/C5/C6 share one corner string and differ only in the hint,
                # so the cell KEY (`<corner>@<hint>`) is the directory, not the
                # corner -- three cells writing one directory would silently
                # overwrite each other (ds section 4.1).
                key = c["key"]
                out = run_dir / "raw" / key / f"r{rep}"
                out.mkdir(parents=True, exist_ok=True)
                rpt = out / "result.rpt"
                if rpt.exists() and "DONE" in rpt.read_text(errors="replace") and not a.force:
                    print(f"[r{rep} {idx+1}/{len(cs)}] {c['id']} {key} done, skipped", flush=True)
                    continue
                print(f"[r{rep} {idx+1}/{len(cs)}] {c['id']} {key} ...", flush=True)
                t0 = time.time()
                rc, kept = _swp.stream_subprocess(binary_cmd(a, c, out), str(out / "run.log"),
                                                  a.timeout, False)
                marks = [l for l in kept.splitlines() if l.startswith(_swp.MARKER_PREFIXES)]
                (out / "markers.txt").write_text("\n".join(marks) + "\n")
                # ds G10: the construction op's own health, straight off stdout.
                for l in kept.splitlines():
                    if l.startswith("DEVSEED "):
                        man["devseed"].setdefault(key, {})[f"r{rep}"] = l.strip()
                man["rc"].setdefault(key, {})[f"r{rep}"] = rc
                man["seconds"].setdefault(key, {})[f"r{rep}"] = round(time.time() - t0)
                save()
                print(f"    rc={rc} {round(time.time()-t0)} s", flush=True)
                uses_dev = c["role"] in ("device", "floor", "sf_witness")
                if rc != 0 and uses_dev:
                    dev_fail += 1
                    if dev_fail >= 2:
                        print("STOP: two consecutive device-cell failures (ds section 9.6)",
                              flush=True)
                        raise SystemExit(2)
                    _swp.reset_tgen(a)
                elif rc == 0:
                    dev_fail = 0
    finally:
        _swp.restore_uncore(prev_unc)
        _swp.restore_governors(prev_gov)
        man.setdefault("uncore_0x620", {})["restored"] = {
            str(n): subprocess.run(["rdmsr", "-p", str(n), "0x620"], capture_output=True,
                                   text=True).stdout.strip() for n in sorted(prev_unc)}
        man["msr_1a4_after_run"] = sorted(set(subprocess.run(
            ["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()))
        man["end"] = datetime.datetime.now().isoformat()
        save()
        lock.unlink(missing_ok=True)
        os.close(rig_fd)
    print(f"\n[done] {run_dir}", flush=True)
    return reduce_phase_b(run_dir)


if __name__ == "__main__":
    sys.exit(main())
