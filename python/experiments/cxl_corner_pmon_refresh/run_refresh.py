"""Driver for doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md, phases A-F.

One `bin/cxl_corner_refresh_probe` invocation per phase, under the BOX-WIDE
flock, with the machine state recorded and restored.

WHAT THIS DRIVER WILL NOT DO
  * Phase Z (Device Bias) is not reachable from here, and `--phase Z` is
    refused.  Host access to HDM concurrent with device-bias access is a known
    server-crash condition on this rig and there is no software bias management
    yet; the user's constraint is that Z comes after ALL other rig work, from a
    boot that excludes the HDM from System RAM, and it may be skipped for good.
    See ds section 4.2 / section 9.1 and CLAUDE.md.
  * It will not share the box.  A live probe binary, a held rig lock or a
    leaked MSR 0x1a4 = 0x2f each REFUSE the run rather than degrade it.

stdlib only.
"""
import argparse
import datetime
import fcntl
import importlib.util
import json
import os
import pathlib
import socket
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


matrix = _load(HERE / "matrix.py", "ccr_matrix")
reduce_mod = _load(HERE / "reduce.py", "ccr_reduce")
_swp = _load(REPO / "python/experiments/cacheline_latency/cacheline_state_lat_sweep.py",
             "csl_sweep")

# The box-wide lock every campaign driver in this tree takes.  Its exclusion is
# the flock, NOT the file's content: nothing truncates it, so a non-empty file
# means "a campaign ran here once", which is true forever.  Open it O_APPEND or
# the note lands on top of another session's first line.
RIG_LOCK = "log/gdir_bw_lat/.rig.lock"

# `comm` is 15 bytes, so every name here is what pgrep -x actually sees.
PROBES = ["cxl_corner_ref", "cacheline_state", "imc_pa_map_pro", "coh_runner",
          "bw_run", "home_interf_pro", "device_bw_lat_p", "host_bw_lat_pro",
          "hitme_bwlat_pro", "dram_bwlat_prob", "cha_imc_bottlen",
          "rsf_ws_bwlat_pr", "device_admissio", "walker_probe", "tgen_test"]

PASSES_FULL = "mem,dir,sf,tor_ins,tor_prq,tor_rrq,hitme"
PASSES_MEM = "mem"


def die(msg):
    print(msg, file=sys.stderr)
    sys.exit(1)


def rig_check(bdf):
    for p in PROBES:
        if subprocess.run(["pgrep", "-x", p], capture_output=True).returncode == 0:
            die(f"REFUSED: {p} is running -- it owns the CHA PMON and/or the FPGA")
    msr = subprocess.run(["rdmsr", "-a", "0x1a4"], capture_output=True,
                         text=True).stdout.split()
    if "2f" in msr:
        die("REFUSED: MSR 0x1a4 reads 0x2f on some core -- a killed run left the "
            "prefetchers off.  Restore the AS-FOUND value (0x20 on this host), not 0x0.")
    _swp.enable_bar(bdf)
    cmdv = subprocess.run(["setpci", "-s", bdf, "COMMAND"], capture_output=True,
                          text=True).stdout.strip()
    boot = pathlib.Path("/proc/sys/kernel/random/boot_id").read_text().strip()
    return {"msr_1a4_before_run": sorted(set(msr)), "pci_command_after_enable": cmdv,
            "boot_id": boot, "probes_checked": PROBES}


def take_rig_lock(run_id):
    os.makedirs(os.path.dirname(RIG_LOCK), exist_ok=True)
    fd = os.open(RIG_LOCK, os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        die(f"REFUSED: another campaign holds the box-wide rig lock {RIG_LOCK}\n"
            f"  {open(RIG_LOCK).read().strip()}")
    prev = open(RIG_LOCK).read().strip()
    if prev:
        print(f"[rig] {RIG_LOCK} carries {len(prev.splitlines())} line(s) of history "
              f"and its flock was FREE -- finished campaigns, not a holder.", flush=True)
    os.write(fd, f"claude cxl_corner_pmon_refresh: run={run_id}, "
                 f"{datetime.datetime.now(datetime.timezone.utc).isoformat()}\n".encode())
    return fd, prev


def probe_cmd(a, phase, out_dir, passes, blocks, pairs, op_ns_path, cells=None,
              pool_cha=None, pool_box=None, m_construct=None, i_construct=None):
    cmd = [os.path.join(a.bin_dir, "cxl_corner_refresh_probe"),
           "--phase", phase, "--passes", passes,
           "--blocks", str(blocks), "--pairs", str(pairs),
           "--batch", str(a.batch), "--tail-us", str(a.tail_us),
           "--hammer-k", str(a.hammer_k), "--class-ops", str(a.class_ops),
           "--settle-us", str(a.settle_us), "--arena-mb", str(a.arena_mb),
           "--pool-cha", str(a.pool_cha if pool_cha is None else pool_cha),
           "--pool-box", str(a.pool_box if pool_box is None else pool_box),
           "--m-construct", m_construct or a.m_construct,
           "--i-construct", i_construct or a.i_construct,
           "--epsilon", str(a.epsilon), "--seed", str(a.seed),
           "--map-in", a.map_in, "--bdf", a.bdf,
           # Phase A WRITES this and every later phase READS it. Each phase is
           # its own process, so without the file phase B silently falls back to
           # the compiled-in window length and every G_WINDOW_NULL fails.
           "--op-ns-file", str(op_ns_path),
           "--out-dir", str(out_dir)]
    # Omit the default so --bin-dir can still run an archived pre-walk probe.
    if a.read_actor != "tasks":
        cmd += ["--read-actor", a.read_actor]
    if a.op_ns:
        cmd += ["--op-ns", str(a.op_ns)]
    if cells:
        cmd += ["--cells", ",".join(cells)]
    if a.dry_run:
        cmd += ["--dry-run"]
    return cmd


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default="log/cxl_corner_pmon_refresh")
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--phases", default="A,B",
                    help="comma list from A,B,C,D,E,F. Z is REFUSED (ds section 4.2)")
    ap.add_argument("--cells", default="", help="explicit D0xx / F0xx list")
    ap.add_argument("--blocks", type=int, default=5)
    ap.add_argument("--pairs", type=int, default=30)
    ap.add_argument("--batch", type=int, default=1)
    ap.add_argument("--read-actor", choices=["tasks", "walk"], default="tasks")
    ap.add_argument("--tail-us", type=int, default=16)
    ap.add_argument("--op-ns", type=int, default=0)
    ap.add_argument("--hammer-k", type=int, default=4000)
    ap.add_argument("--class-ops", type=int, default=2000)
    ap.add_argument("--settle-us", type=int, default=200)
    ap.add_argument("--arena-mb", type=int, default=32)
    ap.add_argument("--pool-cha", type=int, default=15)
    ap.add_argument("--pool-box", type=int, default=-1)
    ap.add_argument("--epsilon", type=float, default=0.10)
    ap.add_argument("--seed", type=int, default=20260908)
    ap.add_argument("--passes", default=PASSES_FULL)
    ap.add_argument("--m-construct", default="dram", choices=("dram", "fwd"))
    ap.add_argument("--i-construct", default="plain", choices=("plain", "read", "write"))
    ap.add_argument("--alt-cha", type=int, default=14,
                    help="phase D: the second CHA to re-check phase B on")
    ap.add_argument("--alt-box", type=int, default=2,
                    help="phase D: the second iMC box slot. It must NAME a box -- -1 means "
                         "'whatever the seed lands on', which is the MAIN run's own rule, so "
                         "the variant would re-measure the same controller and answer nothing. "
                         "Only boxes 0/2/4/6 are populated on this part. A pool that cannot be "
                         "filled on (--pool-cha, --alt-box) is itself phase D's answer: that "
                         "slice does not reach that controller.")
    ap.add_argument("--map-in",
                    default="log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt")
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--timeout", type=int, default=14400)
    ap.add_argument("--no-reduce", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    a.phase_list = [p.strip().upper() for p in a.phases.split(",") if p.strip()]
    if "Z" in a.phase_list:
        ap.error("phase Z (Device Bias) is not implemented and must not be run from "
                 "here: there is no software bias management on this rig, and host "
                 "access to HDM concurrent with device-bias access crashes the "
                 "server. See ds section 4.2 / 9.1 and CLAUDE.md.")
    for p in a.phase_list:
        if p not in "ABCDEF":
            ap.error(f"unknown phase {p}")
    return a


def main(argv=None):
    a = parse_args(argv)
    os.chdir(REPO)
    run_id = a.run_id or datetime.datetime.now().strftime("%Y%m%d_%H%M")
    run_dir = pathlib.Path(a.out_dir) / run_id

    cells = matrix.demand_cells()
    plan = {p: [c["cell_id"] for c in matrix.select(cells, p)] for p in a.phase_list}
    op_ns = run_dir / "op_ns.txt"

    if a.dry_run:
        run_dir.mkdir(parents=True, exist_ok=True)
        for p in a.phase_list:
            d = run_dir / f"phase{p}"
            d.mkdir(parents=True, exist_ok=True)
            cmd = probe_cmd(a, p, d, a.passes, a.blocks, a.pairs, op_ns)
            print(" ".join(cmd))
            subprocess.run(cmd, check=False)
        print(json.dumps({"run_dir": str(run_dir), "plan":
                          {k: len(v) for k, v in plan.items()}}, indent=1))
        return 0

    if os.geteuid() != 0:
        die("needs root (sudo python3 run_refresh.py ...)")
    run_dir.mkdir(parents=True, exist_ok=True)
    rig = rig_check(a.bdf)
    rig_fd, hist = take_rig_lock(run_id)
    rig["rig_lock"] = RIG_LOCK
    rig["rig_lock_history_when_taken"] = hist.splitlines()

    man = dict(run_id=run_id, argv=sys.argv, args=vars(a),
               hostname=socket.gethostname(),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"],
                                      capture_output=True, text=True).stdout.strip(),
               start=datetime.datetime.now().isoformat(),
               spec="doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md",
               device_bias_status="deferred_or_skipped",
               plan={k: len(v) for k, v in plan.items()},
               rig=rig, rc={})

    def save():
        (run_dir / "manifest.json").write_text(json.dumps(man, indent=1))
    save()

    cpus = (2, 4, 6, 34, 36, 38)
    prev_gov = _swp.pin_governors(cpus)
    prev_unc = _swp.pin_uncore((2, 34))
    man["uncore_0x620_as_found"] = {str(k): hex(v) for k, v in prev_unc.items()}
    _swp.warm_cpus(cpus)
    save()

    try:
        for p in a.phase_list:
            d = run_dir / f"phase{p}"
            d.mkdir(parents=True, exist_ok=True)
            # Phase A is instrument + mapping only: the probe builds the pools,
            # runs the DRAM positive control and the null, and stops.
            passes = a.passes if p != "A" else PASSES_MEM
            blocks = a.blocks
            sel = [c.strip() for c in a.cells.split(",") if c.strip()] or None

            # D and E are B's twelve cells again, with ONE variable moved:
            #   D = a different iMC box on the same CHA, then a different CHA
            #       (does the conclusion belong to a controller or a slice?)
            #   E = a different construction, one at a time -- the ds forbids
            #       folding a control's mean into the main construction's.
            if p == "D":
                runs = [("altbox", dict(pool_box=a.alt_box)),
                        ("altcha", dict(pool_cha=a.alt_cha, pool_box=-1))]
            elif p == "E":
                runs = [("i_read", dict(i_construct="read")),
                        ("m_fwd", dict(m_construct="fwd"))]
            else:
                runs = [("", {})]

            rc = 0
            for tag, kw in runs:
                dd = d if not tag else d / tag
                dd.mkdir(parents=True, exist_ok=True)
                cmd = probe_cmd(a, p, dd, passes, blocks, a.pairs, op_ns, sel, **kw)
                print(f"[phase {p}{'/' + tag if tag else ''}] {' '.join(cmd)}", flush=True)
                t0 = time.time()
                rc, _ = _swp.stream_subprocess(cmd, str(dd / "run.log"), a.timeout, False)
                man["rc"][p if not tag else f"{p}/{tag}"] = rc
                man.setdefault("seconds", {})[p if not tag else f"{p}/{tag}"] = \
                    round(time.time() - t0)
                save()
                if rc != 0:
                    break
                if not a.no_reduce and (dd / "windows.csv").exists():
                    try:
                        rows, ev = reduce_mod.reduce_run(dd, a.epsilon)
                        man.setdefault("reduced", {})[str(dd)] = {
                            "summary_rows": len(rows), "evidence_rows": len(ev)}
                    except Exception as e:  # a reduce failure must not lose the raw run
                        man.setdefault("reduce_error", {})[str(dd)] = repr(e)
                    save()
            if rc != 0:
                print(f"[phase {p}] rc={rc} -- stopping", flush=True)
                break
    finally:
        _swp.restore_governors(prev_gov)
        _swp.restore_uncore(prev_unc)
        man["end"] = datetime.datetime.now().isoformat()
        save()
        os.close(rig_fd)
    print(json.dumps({"run_dir": str(run_dir), "rc": man["rc"]}, indent=1))
    return 0 if all(v == 0 for v in man["rc"].values()) else 1


if __name__ == "__main__":
    sys.exit(main())
