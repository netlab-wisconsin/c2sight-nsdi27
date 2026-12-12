"""Driver for doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md.

One `bin/hdm_hb_refresh_probe` invocation per phase, under the BOX-WIDE flock,
with the machine state recorded and restored.

WHAT THIS DRIVER WILL NOT DO
  * Device Bias. `--bias device` is refused here and in the probe. There is no
    software bias management on this rig, host access to HDM concurrent with
    device-bias access is a known server-crash condition, and the user's
    constraint is that Device Bias comes after ALL other rig work and may be
    skipped permanently (CLAUDE.md; ds sections 4.2 and 9).
  * Run without `tor_ipq`. The holder-side IPQ OCCUPANCY is the one pass this
    refresh exists to add; a pass list without it is refused, because inserts
    alone were already available before this run.
  * Share the box. A live probe binary, a held rig lock or a leaked
    MSR 0x1a4 = 0x2f each REFUSE the run rather than degrade it.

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


reduce_mod = _load(HERE / "reduce.py", "hhb_reduce")
_swp = _load(REPO / "python/experiments/cacheline_latency/cacheline_state_lat_sweep.py",
             "csl_sweep")

RIG_LOCK = "log/gdir_bw_lat/.rig.lock"
PROBES = ["cxl_corner_ref", "hdm_hb_refresh", "cacheline_state", "imc_pa_map_pro",
          "coh_runner", "bw_run", "home_interf_pro", "device_bw_lat_p",
          "host_bw_lat_pro", "hitme_bwlat_pro", "dram_bwlat_prob",
          "cha_imc_bottlen", "rsf_ws_bwlat_pr", "device_admissio",
          "walker_probe", "tgen_test", "hb_tap_probe"]

PASSES_FULL = ("mem,dir,sf,tor_ins,tor_prq,tor_rrq,tor_ipq,snoop_split,"
               "snoop_resp,prq_reject")
PASSES_A = "mem"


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
            "prefetchers off. Restore the AS-FOUND value (0x20 on this host), not 0x0.")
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
    os.write(fd, f"claude hdm_host_bias_breakdown_refresh: run={run_id}, "
                 f"{datetime.datetime.now(datetime.timezone.utc).isoformat()}\n".encode())
    return fd, prev


def probe_cmd(a, phase, out_dir, passes, op_ns_path, cells=None, seed=None,
              extra=()):
    cmd = [os.path.join(a.bin_dir, "hdm_hb_refresh_probe"),
           "--phase", phase, "--passes", passes,
           "--blocks", str(a.blocks), "--pairs", str(a.pairs),
           "--lat-blocks", str(a.lat_blocks), "--lat-reps", str(a.lat_reps),
           "--tail-us", str(a.tail_us), "--hammer-k", str(a.hammer_k),
           "--ncand", str(a.ncand), "--settle-us", str(a.settle_us),
           "--arena-mb", str(a.arena_mb), "--host-arena-mb", str(a.host_arena_mb),
           "--pool-cha", str(a.pool_cha), "--evict-mb", str(a.evict_mb),
           "--epsilon", str(a.epsilon),
           "--seed", str(a.seed if seed is None else seed),
           "--map-in", a.map_in, "--bdf", a.bdf,
           "--op-ns-file", str(op_ns_path), "--out-dir", str(out_dir)]
    cmd += list(extra)
    if cells:
        cmd += ["--cells", ",".join(cells)]
    if a.trace:
        cmd += ["--trace", "--trace-ops", str(a.trace_ops)]
    if a.no_pmon:
        cmd += ["--no-pmon"]
    if a.no_latency:
        cmd += ["--no-latency"]
    if a.dry_run:
        cmd += ["--dry-run"]
    return cmd


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default="log/hdm_host_bias_breakdown_refresh")
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--phases", default="A,B",
                    help="comma list from A,B,C,D")
    ap.add_argument("--cells", default="", help="explicit H0xx/R0xx/C0xx/P0xx/F0xx/T0xx list")
    ap.add_argument("--bias", default="host", choices=("host",),
                    help="host only; device bias is the user's LAST rig work")
    ap.add_argument("--write-mode", default="plain", choices=("plain",),
                    help="the main matrix is unfenced; the fenced twins are their own cells")
    ap.add_argument("--blocks", type=int, default=5)
    ap.add_argument("--pairs", type=int, default=30)
    ap.add_argument("--lat-blocks", type=int, default=5)
    ap.add_argument("--lat-reps", type=int, default=8)
    ap.add_argument("--tail-us", type=int, default=0)
    ap.add_argument("--hammer-k", type=int, default=4000)
    ap.add_argument("--ncand", type=int, default=1024)
    ap.add_argument("--settle-us", type=int, default=200)
    ap.add_argument("--arena-mb", type=int, default=16)
    ap.add_argument("--host-arena-mb", type=int, default=32)
    ap.add_argument("--pool-cha", type=int, default=15)
    ap.add_argument("--evict-mb", type=int, default=96)
    ap.add_argument("--epsilon", type=float, default=0.10)
    ap.add_argument("--seed", type=int, default=20260909)
    ap.add_argument("--alt-seed", type=int, default=20260910,
                    help="phase D: an INDEPENDENTLY mapped pool for the same cells")
    ap.add_argument("--passes", default=PASSES_FULL)
    ap.add_argument("--trace", action="store_true",
                    help="run the media tap pilot; every row is a capture LOWER BOUND")
    ap.add_argument("--trace-ops", type=int, default=64)
    ap.add_argument("--no-pmon", action="store_true",
                    help="skip the counted windows (a trace-only or latency-only pass)")
    ap.add_argument("--no-latency", action="store_true",
                    help="skip the latency phase")
    ap.add_argument("--map-in",
                    default="log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt")
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--timeout", type=int, default=21600)
    ap.add_argument("--no-reduce", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    a.phase_list = [p.strip().upper() for p in a.phases.split(",") if p.strip()]
    for p in a.phase_list:
        if p not in "ABCD":
            ap.error(f"unknown phase {p}")
    if "tor_ipq" not in a.passes and not a.no_pmon:
        ap.error("--passes must include tor_ipq: the holder-side IPQ OCCUPANCY is "
                 "the required addition of this refresh (ds section 5.1)")
    return a


def main(argv=None):
    a = parse_args(argv)
    os.chdir(REPO)
    run_id = a.run_id or datetime.datetime.now().strftime("%Y%m%d_%H%M")
    run_dir = pathlib.Path(a.out_dir) / run_id
    op_ns = run_dir / "op_ns.txt"

    if a.dry_run:
        run_dir.mkdir(parents=True, exist_ok=True)
        for p in a.phase_list:
            d = run_dir / f"phase{p}"
            d.mkdir(parents=True, exist_ok=True)
            cmd = probe_cmd(a, p, d, a.passes if p != "A" else PASSES_A, op_ns)
            print(" ".join(cmd))
            subprocess.run(cmd, check=False)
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
               spec="doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md",
               bias="host", device_bias_status="refused_not_implemented",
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
            passes = a.passes if p != "A" else PASSES_A
            sel = [c.strip() for c in a.cells.split(",") if c.strip()] or None
            # Phase D repeats phase B's cells on an INDEPENDENTLY mapped pool.
            # A second pool is the point; the same seed would rebuild the same
            # sixteen lines and answer nothing.
            seed = a.alt_seed if p == "D" else None
            cmd = probe_cmd(a, p, d, passes, op_ns, sel, seed)
            print(f"[phase {p}] {' '.join(cmd)}", flush=True)
            t0 = time.time()
            rc, _ = _swp.stream_subprocess(cmd, str(d / "run.log"), a.timeout, False)
            man["rc"][p] = rc
            man.setdefault("seconds", {})[p] = round(time.time() - t0)
            save()
            if not a.no_reduce and (d / "windows.csv").exists():
                try:
                    rows, cov = reduce_mod.reduce_run(d, a.epsilon)
                    man.setdefault("reduced", {})[str(d)] = {
                        "summary_rows": len(rows), "coverage_rows": len(cov)}
                except Exception as e:   # a reduce failure must not lose the raw run
                    man.setdefault("reduce_error", {})[str(d)] = repr(e)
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
