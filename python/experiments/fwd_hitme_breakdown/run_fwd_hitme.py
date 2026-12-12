#!/usr/bin/env python3
"""run_fwd_hitme.py — drive one fwd_hitme_breakdown run.
Design: doc/specs/2026-08-28-fwd-hitme-breakdown-ds.zh.md (§3 roles, §4 matrix
and order, §5 G9 rig gate, §7 outputs, §9 dangers).  Results:
doc/opened_issues/fwd_hitme_breakdown/README.md.

    sudo python3 run_fwd_hitme.py --smoke            # cells 1-4, 1 rep, 8 tests, 2 pmon reps
    sudo python3 run_fwd_hitme.py                    # the ds matrix: 12 cells x 3 reps
    python3 run_fwd_hitme.py --dry-run               # plan + every command, touches nothing
    python3 reduce_fwd_hitme.py log/fwd_hitme_breakdown/<run_id>   # reduce only

Every cell is one bin/cacheline_state_latency invocation.  The rig is a
singleton twice over (FPGA + CHA PMON): this script refuses to start while any
other probe is alive or any known rig lock is held, refuses a leaked 0x2f in
MSR 0x1a4, re-arms the PCIe BAR, pins governors + uncore for the run and
restores them on exit.  stdlib only.
"""
import argparse, datetime, importlib.util, json, os, pathlib, random, socket, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]

def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m

_swp = _load(REPO / "python/experiments/cacheline_latency/cacheline_state_lat_sweep.py", "csl_sweep")
red = _load(HERE / "reduce_fwd_hitme.py", "reduce_fwd_hitme")

# ds §4, verbatim: id, corner, home, start_node, start_state, op_node, op, dev_hint, m_construct, role
CELLS = [
    (1,  "S1.S0_M.S1_R",         "S1", "S0",  "M", "S1",  "R", None,     "dram", "host bar, GDir"),
    (2,  "S1.S0_M.S1_R",         "S1", "S0",  "M", "S1",  "R", None,     "fwd",  "host bar, HitMe"),
    (3,  "S1.S0_M.CXL_R-shared", "S1", "S0",  "M", "CXL", "R", "shared", "dram", "device bar, GDir"),
    (4,  "S1.S0_M.CXL_R-shared", "S1", "S0",  "M", "CXL", "R", "shared", "fwd",  "device bar, HitMe"),
    (5,  "S1.S0_M.CXL_R-nc",     "S1", "S0",  "M", "CXL", "R", "nc",     "dram", "device fill differential"),
    (6,  "S1.S0_M.CXL_R-nc",     "S1", "S0",  "M", "CXL", "R", "nc",     "fwd",  "device fill differential"),
    (7,  "S1.S1_M.S1_R",         "S1", "S1",  "M", "S1",  "R", None,     "dram", "twin: local holder"),
    (8,  "S1.S1_M.CXL_R-nc",     "S1", "S1",  "M", "CXL", "R", "nc",     "dram", "twin: local holder"),
    (9,  "S1.S1_M.CXL_R-shared", "S1", "S1",  "M", "CXL", "R", "shared", "dram", "twin: local holder"),
    (10, "S1.CXL_E.CXL_R-nc",    "S1", "CXL", "E", "CXL", "R", "nc",     "dram", "twin: HMC Lkup"),
    (11, "S1.S1_S.CXL_R-nc",     "S1", "S1",  "S", "CXL", "R", "nc",     "dram", "twin: CXL Cross"),
    (12, "S1.S1_S.CXL_R-shared", "S1", "S1",  "S", "CXL", "R", "shared", "dram", "twin: HMC Fill"),
]
# comm is 15 bytes: every name below is what `ps`/pgrep -x actually see
PROBES = ["cacheline_state", "hitme_s1_batch_", "hitme_bwlat_pro", "home_interf_pro", "device_bw_lat_p",
          "host_bw_lat_pro", "hitme_warm_col", "imc_pa_map_pro", "coh_runner", "bw_run", "walker_probe",
          "dram_bwlat_prob", "cha_imc_bottlen"]
LOCKS = ["log/gdir_bw_lat/.rig.lock", "log/hitme_bwlat/.rig.lock", "log/home_interference/.rig.lock",
         "log/hitme_bwlat_s1_batch/.rig.lock"]

def cell_key(c): return f"{c[1]}@{c[8]}"

def order_for_rep(cells, rep, seed):
    """ds §4: block-random per rep, but a corner's dram/fwd pair stays ADJACENT
    (inner order random) so the two regimes never sit hours apart."""
    rng = random.Random(seed * 1000 + rep)
    groups = {}
    for c in cells: groups.setdefault(c[1], []).append(c)
    gl = list(groups.values()); rng.shuffle(gl)
    out = []
    for g in gl:
        g = list(g); rng.shuffle(g); out += g
    return out

def _cells_arg(s):
    out = []
    for part in s.split(","):
        if "-" in part: a, b = part.split("-"); out += list(range(int(a), int(b) + 1))
        else: out.append(int(part))
    return out

def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default="log/fwd_hitme_breakdown")
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--cells", type=_cells_arg, default=_cells_arg("1-12"))
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--tests", type=int, default=128)
    ap.add_argument("--iters", type=int, default=64)
    ap.add_argument("--pmon-reps", type=int, default=5)
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--cha-pin", type=int, default=15)          # ds §11.4
    ap.add_argument("--cha-bucket", type=int, default=16)
    ap.add_argument("--cpu-s0", type=int, default=2)            # ds §3.1: never cpu 0 / cpu 32
    ap.add_argument("--cpu-s1", type=int, default=34)
    ap.add_argument("--op-cpu-s0", type=int, default=4)
    ap.add_argument("--op-cpu-s1", type=int, default=36)
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--timeout", type=int, default=1800)
    ap.add_argument("--smoke", action="store_true", help="cells 1-4, 1 rep, 8 tests, 2 pmon reps")
    ap.add_argument("--force", action="store_true", help="re-run cells that already have a DONE result.rpt")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    if a.smoke:
        a.reps, a.tests, a.pmon_reps = 1, min(a.tests, 8), min(a.pmon_reps, 2)
        if a.cells == _cells_arg("1-12"): a.cells = [1, 2, 3, 4]
    for cpu in (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1):
        if cpu in (0, 32): ap.error(f"cpu {cpu} is a package's first cpu: CHA MSR reads IPI it (ds §3.1)")
    return a

def binary_cmd(a, c, out_dir):
    cid, corner, home, sn, ss, on, op, hint, mc, _ = c
    cmd = ["sudo", os.path.join(a.bin_dir, "cacheline_state_latency"),
           "--home", home, "--start-node", sn, "--start-state", ss, "--op-node", on, "--op", op,
           "--tests", str(a.tests), "--iters", str(a.iters), "--seed", str(a.seed),
           "--pmon-reps", str(a.pmon_reps), "--cpu-s0", str(a.cpu_s0), "--cpu-s1", str(a.cpu_s1),
           "--m-construct", mc, "--pmon-cha-calib", "--cha-pin", str(a.cha_pin), "--cha-bucket", str(a.cha_bucket),
           "--sweep-mode", "scan", "--prefetch", "off", "--freq-pin", "on", "--s-construct", "two_core",
           "--bdf", a.bdf, "--out-dir", str(out_dir)]
    if on == "S1": cmd += ["--op-cpu", str(a.op_cpu_s1)]
    if on == "S0": cmd += ["--op-cpu", str(a.op_cpu_s0)]
    if on == "CXL": cmd += ["--dev-rd-hint", hint]
    return cmd

def die(msg): print(msg, file=sys.stderr); sys.exit(1)

def rig_check(a):
    """ds §5 G9 / §9: refuse rather than share the rig."""
    for p in PROBES:
        if subprocess.run(["pgrep", "-x", p], capture_output=True).returncode == 0:
            die(f"REFUSED: {p} is running -- it owns the CHA PMON and/or the FPGA")
    for l in LOCKS:
        if os.path.exists(l):
            held = os.path.getsize(l) > 0 or subprocess.run(["flock", "-n", l, "true"]).returncode != 0
            if held: die(f"REFUSED: rig lock {l} is held ({open(l).read().strip() or 'flock'})")
    msr = subprocess.run(["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()
    if "2f" in msr:
        die("REFUSED: MSR 0x1a4 reads 0x2f on some core -- a killed run left the prefetchers off.\n"
            "  for c in $(seq 0 127); do [ \"$(sudo rdmsr -p $c 0x1a4)\" = 2f ] && sudo wrmsr -p $c 0x1a4 0x20; done")
    _swp.enable_bar(a.bdf)
    cmdv = subprocess.run(["setpci", "-s", a.bdf, "COMMAND"], capture_output=True, text=True).stdout.strip()
    return {"msr_1a4_before_run": sorted(set(msr)), "pci_command_after_enable": cmdv,
            "probes_checked": PROBES, "locks_checked": LOCKS}

def main(argv=None):
    a = parse_args(argv)
    cells = [c for c in CELLS if c[0] in a.cells]
    run_id = a.run_id or (datetime.datetime.now().strftime("%Y%m%d_%H%M") + ("_smoke" if a.smoke else ""))
    run_dir = pathlib.Path(a.out_dir) / run_id
    order = {f"r{rep}": [cell_key(c) for c in order_for_rep(cells, rep, a.seed)] for rep in range(1, a.reps + 1)}
    if a.dry_run:
        print(json.dumps({"run_dir": str(run_dir), "order": order}, indent=1))
        for rep in range(1, a.reps + 1):
            for c in order_for_rep(cells, rep, a.seed):
                print(" ".join(binary_cmd(a, c, run_dir / "raw" / cell_key(c) / f"r{rep}")))
        return 0
    if os.geteuid() != 0: die("needs root (sudo python3 run_fwd_hitme.py ...)")
    os.chdir(REPO)
    run_dir.mkdir(parents=True, exist_ok=True)
    rig = rig_check(a)
    lock = pathlib.Path(a.out_dir) / ".rig.lock"
    lock.write_text(f"pid={os.getpid()} who=fwd_hitme run={run_id} start={datetime.datetime.now().isoformat()}\n")
    man = dict(run_id=run_id, argv=sys.argv, args=vars(a), hostname=socket.gethostname(),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip(),
               start=datetime.datetime.now().isoformat(), cells=[list(c) for c in cells], order=order,
               cpu_s0=a.cpu_s0, cpu_s1=a.cpu_s1, op_cpu_s0=a.op_cpu_s0, op_cpu_s1=a.op_cpu_s1,
               cha_pin=a.cha_pin, cha_bucket=a.cha_bucket, rig=rig, rc={})
    def save(): (run_dir / "manifest.json").write_text(json.dumps(man, indent=1))
    save()
    timing_cpus = (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1)
    prev_gov = _swp.pin_governors(timing_cpus); prev_unc = _swp.pin_uncore((a.cpu_s0, a.cpu_s1))
    _swp.warm_cpus(timing_cpus)
    try:
        for rep in range(1, a.reps + 1):
            for idx, c in enumerate(order_for_rep(cells, rep, a.seed)):
                key = cell_key(c); out = run_dir / "raw" / key / f"r{rep}"; out.mkdir(parents=True, exist_ok=True)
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
                if rc != 0 and c[5] == "CXL":
                    _swp.reset_tgen(a)          # ladder + BAR re-arm; the next cell continues
    finally:
        _swp.restore_uncore(prev_unc); _swp.restore_governors(prev_gov)
        man["msr_1a4_after_run"] = sorted(set(subprocess.run(["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()))
        man["end"] = datetime.datetime.now().isoformat(); save()
        lock.unlink(missing_ok=True)
    red.reduce(run_dir)
    return 0

if __name__ == "__main__":
    sys.exit(main())
