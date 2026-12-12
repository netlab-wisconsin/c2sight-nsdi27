#!/usr/bin/env python3
"""run_d2c_return_path.py -- drive one d2c_return_path run.

Design: doc/specs/2026-09-04-d2c-return-path-ds.zh.md
        (§3 shapes, §4 phases and order, §5 gates, §7 outputs, §9 dangers).
Results: doc/opened_issues/d2c_return_path/README.md.

    python3  run_d2c_return_path.py --dry-run     # plan + every command, touches nothing
    sudo python3 run_d2c_return_path.py --phase 0 # ds §4 phase 0: --dry-run every cell
    sudo python3 run_d2c_return_path.py           # phases 0..3, the whole thing
    python3  reduce_d2c.py log/d2c_return_path/<run_id>

The question: is the ~30 ns the Path-2 device-read bar cannot model the
Direct2Core return shortcut -- something the host gets and the device cannot?
Two arms, and neither answers alone (ds §1):

  ARM_B  a 2x2 of `bin/cacheline_state_latency` cells whose ONLY variable is
         the in-memory directory bit (--start-node) and the requester
         (--op-node).  H-D2C predicts the host moves ~30 ns and the device does
         not.  No new C code: every knob is an existing flag.
  ARM_A  `bin/imc_cas_corner` under `perf stat -a`, counting M2M
         DIRECT2CORE_NOT_TAKEN_DIRSTATE per DRAM read.  It can only KILL a
         hypothesis (ds §10.3), which is why it runs beside ARM_B and not
         instead of it.

Phase 3 is the seam between them: B1/B2 re-run with the M2M events bracketed
outside the process, so the same pair of cells carries both the directory state
(ARM_B's CHA PMON, phase 1) and the D2C refusal count.

HOW PHASE 3 SHARES THE M2M BOXES WITH THE BINARY -- it does not.  The binary
programs the M2M boxes itself, through PCICFG, on counters 0 and 1, and resets
the whole box (BOX_CTL bit 9) once per replay window; the global freeze MSR
0x2ff0 stops every perf uncore counter for the frozen half of each window too.
A `perf stat` spanning the whole process would therefore read garbage.  So the
perf window is CLOSED at the `CASE case=` marker the binary prints the instant
its timed phase ends and before it opens a single PMON register.  The window is
then exactly: this corner's page build, state construction and timed loop --
which is the traffic the question is about -- and the CHA PMON replay that
follows is outside it.  The directory state for those two cells comes from
phase 1 instead, which is the seam ds §3.2 asks for.  (`--pmon-reps 0` would
have been simpler, but main.c refuses reps < 1.)

The rig is a singleton twice over (FPGA + CHA PMON).  This driver refuses to
start while another probe is alive or the box-wide flock is held, refuses a
leaked 0x2f in MSR 0x1a4, re-arms the PCIe BAR, pins governors + uncore, and
restores exactly what it READ.  stdlib only.
"""
import argparse, datetime, fcntl, importlib.util, json, os, pathlib, select, socket, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


_swp = _load(REPO / "python/experiments/cacheline_latency/cacheline_state_lat_sweep.py", "csl_sweep")
cells = _load(HERE / "d2c_cells.py", "d2c_cells")
red = _load(HERE / "reduce_d2c.py", "reduce_d2c")

# comm is 15 bytes: every name below is what `ps` / `pgrep -x` actually see.
PROBES = ["cacheline_state", "imc_cas_corner", "imc_cas_worklo", "hitme_s1_batch_",
          "hitme_bwlat_pro", "home_interf_pro", "device_bw_lat_p", "host_bw_lat_pro",
          "hitme_warm_col", "imc_pa_map_pro", "coh_runner", "bw_run", "walker_probe",
          "dram_bwlat_prob", "cha_imc_bottlen"]
# The box-wide lock; its exclusion is the flock, NOT the file's contents (a
# non-empty .rig.lock is a finished campaign's history, not a live holder).
RIG_LOCK = "log/gdir_bw_lat/.rig.lock"
LOCKS = ["log/hitme_bwlat/.rig.lock", "log/home_interference/.rig.lock",
         "log/hitme_bwlat_s1_batch/.rig.lock", "log/fwd_hitme_breakdown/.rig.lock",
         "log/breakdown_tor_residency/.rig.lock"]

# ds §9.7: the uncore PMON global freeze. cacheline_state_latency leaves it SET
# on exit (main.c's pmon_freeze_all(...,1)), and while it is set every perf
# uncore counter reads 0 -- so it is cleared before every bracketed window.
FREEZE_MSR = "0x2ff0"


def die(msg):
    print(msg, file=sys.stderr)
    sys.exit(1)


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default="log/d2c_return_path")
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--phase", type=lambda s: [int(x) for x in s.split(",")],
                    default=[0, 1, 2, 3], help="ds §4 phases to run (default 0,1,2,3)")
    ap.add_argument("--cells", default="", help="restrict ARM_B to these ids, e.g. B1,B2")
    ap.add_argument("--reps", type=int, default=3)              # ds §4
    ap.add_argument("--tests", type=int, default=16)            # 16 x 64 = 1024 timed ops
    ap.add_argument("--iters", type=int, default=64)
    ap.add_argument("--pmon-reps", type=int, default=30)
    ap.add_argument("--phase3-tests", type=int, default=1000,
                    help="the phase-3 perf window is only the timed phase, and the "
                         "binary spends ~1 ms per test ramping the op core, so the "
                         "window needs many tests before the M2M counts clear ambient "
                         "(measured idle: ~97k m2m_imc_rd/s and ~1.6k d2c_nt_dir/s on S1)")
    ap.add_argument("--arm-a-ops", type=float, default=10.0, help="millions of ops per ARM_A mode")
    ap.add_argument("--arm-a-nlines", type=int, default=8192)   # ds §3.3: 512 KB
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--cha-pin", type=int, default=15)          # ds §3.3
    ap.add_argument("--cha-bucket", type=int, default=16)
    ap.add_argument("--cpu-s0", type=int, default=2)            # never a package's first cpu
    ap.add_argument("--cpu-s1", type=int, default=34)
    ap.add_argument("--op-cpu-s0", type=int, default=4)
    ap.add_argument("--op-cpu-s1", type=int, default=36)
    ap.add_argument("--cosharer-s0", type=int, default=6)
    ap.add_argument("--cosharer-s1", type=int, default=38)
    ap.add_argument("--node-s1", type=int, default=1)
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--timeout", type=int, default=1800)
    ap.add_argument("--force", action="store_true", help="re-run cells that already have a DONE rpt")
    ap.add_argument("--no-reduce", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    for cpu in (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1, a.cosharer_s0, a.cosharer_s1):
        if cpu in (0, 32):
            ap.error(f"cpu {cpu} is a package's first cpu: a CHA MSR read IPIs it")
    # The keeper, the op core and the two_core co-sharer must be three DIFFERENT
    # cores on the socket, or B5 measures the keeper's own L1 hit and B5s builds
    # its Shared state on the very core that is about to be timed.
    if len({a.cpu_s1, a.op_cpu_s1, a.cosharer_s1}) != 3:
        ap.error("--cpu-s1 / --op-cpu-s1 / --cosharer-s1 must be three distinct cores "
                 "(else a diagonal corner measures an L1 hit, ds §10.7 / event 21)")
    if len({a.cpu_s0, a.op_cpu_s0, a.cosharer_s0}) != 3:
        ap.error("--cpu-s0 / --op-cpu-s0 / --cosharer-s0 must be three distinct cores")
    return a


# ── command builders ────────────────────────────────────────────────────────
def binary_cmd(a, cell, out_dir, phase3=False):
    home, sn, ss = cell["home"], cell["start_node"], cell["start_state"]
    on, op, hint = cell["op_node"], cell["op"], cell["hint"]
    cmd = [os.path.join(a.bin_dir, "cacheline_state_latency"),
           "--home", home, "--start-node", sn, "--start-state", ss,
           "--op-node", on, "--op", op,
           "--tests", str(a.phase3_tests if phase3 else a.tests),
           "--iters", str(a.iters), "--seed", str(a.seed),
           "--cpu-s0", str(a.cpu_s0), "--cpu-s1", str(a.cpu_s1),
           "--cosharer-s0", str(a.cosharer_s0), "--cosharer-s1", str(a.cosharer_s1),
           "--sweep-mode", "scan", "--prefetch", "off", "--freq-pin", "on",
           "--s-construct", "two_core", "--bdf", a.bdf, "--out-dir", str(out_dir)]
    if phase3:
        # See the module docstring: perf owns the M2M boxes until the `CASE`
        # marker.  The CHA replay after it is dead weight here (phase 1 already
        # measured this cell's counters), so it runs at the cheapest legal
        # setting -- main.c refuses --pmon-reps 0.
        cmd += ["--pmon-reps", "1", "--no-full"]
    else:
        cmd += ["--pmon-reps", str(a.pmon_reps), "--pmon-cha-calib",
                "--cha-pin", str(a.cha_pin), "--cha-bucket", str(a.cha_bucket)]
    if on == "S1":
        cmd += ["--op-cpu", str(a.op_cpu_s1)]
    if on == "S0":
        cmd += ["--op-cpu", str(a.op_cpu_s0)]
    if ss == "I" and cell.get("i_construct", "plain") != "plain":
        cmd += ["--i-construct", cell["i_construct"]]
    if on == "CXL" and op == "R":
        cmd += ["--dev-rd-hint", hint]
        # ds §5 G6: without an IDLE arm a device cell's counters are RAW totals
        # over one long FPGA window and nothing in them is per-op.
        if not phase3:
            cmd += ["--pmon-idle", "matched"]
    return cmd


def arm_a_cmd(a, cell):
    """bin/imc_cas_corner <mode> <ops_M> <cpu> <node> <bdf> <nlines> <cosharer> <home>.
    All eight positionals always, so argv[8]=home is reachable at all.

    `cpu` is "s0"/"s1" in the cell table, not a number: which SOCKET runs the
    loop is the whole point of A5/A6, and writing a bare core id there would
    let a later core-renumbering silently turn a remote arm into a local one."""
    cpu = a.op_cpu_s1 if cell["cpu"] == "s1" else a.op_cpu_s0
    cosh = a.cosharer_s1 if cell["cpu"] == "s1" else a.cosharer_s0
    return [os.path.join(a.bin_dir, "imc_cas_corner"), cell["mode"], str(a.arm_a_ops),
            str(cpu), str(cell["node"]), a.bdf, str(a.arm_a_nlines), str(cosh), "S1"]


def perf_wrap(perf_out, inner, with_cha=True, events=None):
    """`events` overrides this experiment's own event string, and ONLY that.
    It exists because the path3breakdown/d2c_witness driver reuses this whole
    bracket -- open/close, the `cat` trick, the freeze thaw -- with a different
    set of counters (doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md §8).
    None keeps the previous behaviour exactly."""
    return (["perf", "stat", "-a", "--per-socket", "-x,", "-e",
             events if events is not None else cells.perf_events(with_cha),
             "-o", str(perf_out), "--"] + inner)


# ── rig hygiene ─────────────────────────────────────────────────────────────
def clear_freeze(a):
    """Thaw the uncore PMON global freeze on both packages (ds §9.7)."""
    for cpu in (a.cpu_s0, a.cpu_s1):
        subprocess.run(["wrmsr", "-p", str(cpu), FREEZE_MSR, "0"],
                       stderr=subprocess.DEVNULL)


def read_freeze(a):
    out = {}
    for cpu in (a.cpu_s0, a.cpu_s1):
        r = subprocess.run(["rdmsr", "-p", str(cpu), FREEZE_MSR],
                           capture_output=True, text=True)
        out[str(cpu)] = r.stdout.strip()
    return out


# ── HW prefetchers (ds §3.3 / §9.2) ─────────────────────────────────────────
# bin/cacheline_state_latency owns this for itself (--prefetch off, restored on
# exit and on SIGINT).  bin/imc_cas_corner does NOT touch MSR 0x1a4 at all, so
# ARM_A gets its bracket here -- and ONLY around ARM_A: if 0x2f were already in
# place when a cacheline_state_latency cell started, that binary would read 0x2f
# as its own as-found value and "restore" the prefetchers off for good.
PREFETCH_OFF = 0x2F          # bits 0-3 classic + bit 5 AMP; 0xf is not enough on SPR


def prefetch_off(cpus):
    """-> {cpu: as_found_hex}.  Restore writes THESE values back, never 0x0:
    this host reads back 0x20 (AMP already disabled) and writing 0 would ENABLE
    a prefetcher that was off when we arrived."""
    saved = {}
    for c in sorted(set(cpus)):
        r = subprocess.run(["rdmsr", "-p", str(c), "0x1a4"], capture_output=True, text=True)
        v = r.stdout.strip()
        if not v:
            print(f"WARN: cannot read MSR 0x1a4 on cpu{c}; leaving its prefetchers alone")
            continue
        saved[c] = v
        subprocess.run(["wrmsr", "-p", str(c), "0x1a4", hex(PREFETCH_OFF)],
                       stderr=subprocess.DEVNULL)
    if saved:
        print(f"prefetch: MSR 0x1a4 -> 0x2f on cpu(s) {sorted(saved)} "
              f"(as-found {sorted(set(saved.values()))})", flush=True)
    return saved


def prefetch_restore(saved):
    for c, v in saved.items():
        # rdmsr prints bare hex ("20"); hex(int(v,16)) round-trips it safely --
        # a naive "0x"+v.lstrip("0x") turns a read of "0" into the literal "0x".
        subprocess.run(["wrmsr", "-p", str(c), "0x1a4", hex(int(v, 16))],
                       stderr=subprocess.DEVNULL)
    if saved:
        print(f"prefetch: MSR 0x1a4 restored on cpu(s) {sorted(saved)}", flush=True)


def take_rig_lock(run_id, who="d2c_return_path"):
    """Take the box-wide flock and hold the fd for the life of the process.
    O_APPEND because this file is a shared, append-only campaign log."""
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
        print(f"[rig] {RIG_LOCK} carries {len(prev.splitlines())} line(s) of history and its "
              f"flock was FREE -- finished campaigns, not a holder. Last line:\n"
              f"      {prev.splitlines()[-1]}", flush=True)
    os.write(fd, f"claude {who}: run={run_id}, "
                 f"{datetime.datetime.now(datetime.timezone.utc).isoformat()}\n".encode())
    return fd, prev


def rig_check(a):
    """ds §9 / §5 G7: refuse rather than share the rig."""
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
            "boot_id": boot, "mapping_epoch": boot,   # PA->iMC map is per-boot
            "probes_checked": PROBES, "locks_checked": LOCKS + [RIG_LOCK],
            "freeze_0x2ff0_before_run": read_freeze(a)}


# ── phases ──────────────────────────────────────────────────────────────────
def phase0(a, run_dir, cell_list):
    """ds §4 phase 0: --dry-run every ARM_B cell and check the corner string the
    binary prints against the one this driver built.  A mismatch here is a typo
    that would otherwise be discovered only in the results doc."""
    lines, bad = [], []
    for cell in cell_list:
        cmd = binary_cmd(a, cell, run_dir / "raw" / "phase0", phase3=False) + ["--dry-run"]
        p = subprocess.run(cmd, capture_output=True, text=True)
        lines.append(f"$ {' '.join(cmd)}")
        lines.append(p.stdout.rstrip() or p.stderr.rstrip())
        want = cells.corner_of(cell)
        # the binary's own name drops the device hint; compare on the stem
        stem = want.split("-", 1)[0]
        got, got_ic = "", "plain"
        for ln in p.stdout.splitlines():
            if ln.startswith("PLAN case="):
                got = ln.split("=", 1)[1].split()[0]
            if "i_construct=" in ln:
                got_ic = ln.split("i_construct=", 1)[1].split()[0]
        if got != stem:
            bad.append(f"{cell['id']}: driver says {stem!r}, binary says {got!r}")
        if got_ic != cell.get("i_construct", "plain"):
            bad.append(f"{cell['id']}: i_construct {cell.get('i_construct')!r} "
                       f"but binary planned {got_ic!r}")
        lines.append("")
    for cell in [c for c in cell_list if c["id"] in cells.PHASE3_CELLS]:
        cmd = binary_cmd(a, cell, run_dir / "raw" / "phase0", phase3=True) + ["--dry-run"]
        p = subprocess.run(cmd, capture_output=True, text=True)
        lines += [f"$ (phase 3) {' '.join(cmd)}", p.stdout.rstrip() or p.stderr.rstrip(), ""]
    for c in cells.CELLS_A:
        lines.append(f"$ (ARM_A {c['id']}) " + " ".join(perf_wrap("<perf.csv>", arm_a_cmd(a, c))))
    txt = "\n".join(lines) + "\n"
    if bad:
        txt += "\nPHASE 0 MISMATCH:\n  " + "\n  ".join(bad) + "\n"
    (run_dir / "phase0_dryrun.txt").write_text(txt)
    print(txt)
    if bad:
        die("REFUSED: phase 0 corner-name mismatch (see above)")
    return txt


def run_binary(a, man, save, cell, rep, run_dir, sub, phase3):
    key = cell["id"]
    out = run_dir / "raw" / sub / key / f"r{rep}"
    out.mkdir(parents=True, exist_ok=True)
    rpt = out / "result.rpt"
    if rpt.exists() and "DONE" in rpt.read_text(errors="replace") and not a.force:
        print(f"    [{sub} {key} r{rep}] done, skipped", flush=True)
        return 0
    inner = binary_cmd(a, cell, out, phase3=phase3)
    t0 = time.time()
    if phase3:
        rc, kept, win = run_windowed(a, inner, out)
    else:
        rc, kept = _swp.stream_subprocess(inner, str(out / "run.log"), a.timeout, False)
        win = None
    wall = time.time() - t0
    marks = [l for l in kept.splitlines() if l.startswith(_swp.MARKER_PREFIXES)]
    (out / "markers.txt").write_text("\n".join(marks) + "\n")
    if phase3:
        # The divisor for the phase-3 per-op columns is the TIMED sample count.
        # The window also holds the page build and the state construction, so
        # m2m_imc_rd_per_op is > 1 by construction; the number to read is the
        # d2c_nt_dir rate, and the B1-vs-B2 difference in it.
        ops = 0
        for l in kept.splitlines():
            if l.startswith("CASE case=") and " samples=" in l:
                ops = int(l.split(" samples=")[1].split()[0])
        (out / "meta.json").write_text(json.dumps(
            {"ops": ops, "window_s": round(win or wall, 3), "kind": "armB_perf",
             "cell": key, "rep": rep, "process_s": round(wall, 3)}, indent=1))
    man["rc"].setdefault(f"{sub}/{key}", {})[f"r{rep}"] = rc
    man.setdefault("seconds", {}).setdefault(f"{sub}/{key}", {})[f"r{rep}"] = round(wall)
    save()
    print(f"    [{sub} {key} r{rep}] rc={rc} {round(wall)} s"
          + (f" (perf window {win:.2f} s, {ops} timed ops)" if phase3 else ""), flush=True)
    return rc


def open_perf_window(a, out, with_cha=True, events=None):
    """Open a perf bracket that STAYS OPEN until close_perf_window().

    perf's workload is `cat` on a pipe, and the window is closed by closing that
    pipe: cat sees EOF, exits, and perf reaps it, writes its counts and exits
    with rc 0.  SIGINT does NOT work here -- perf keeps waiting on its child, and
    a second SIGINT (which the old finally-block sent) kills it before it writes,
    which is how the first v1 run produced twelve 0-byte perf.csv files.  `cat`
    blocks in read(), so the bracket itself adds no traffic to the window.
    """
    clear_freeze(a)
    p = subprocess.Popen(perf_wrap(out / "perf.csv", ["cat"], with_cha, events),
                         stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    time.sleep(0.3)                       # let perf arm the boxes
    return p


def close_perf_window(p):
    try:
        p.stdin.close()
    except (OSError, ValueError):
        pass
    try:
        return p.wait(timeout=60)
    except subprocess.TimeoutExpired:
        p.kill()
        return -1


def run_windowed(a, inner, out, events=None):
    """Run `inner`, with the perf bracket OPEN from just before it starts until
    the `CASE case=` marker -- the moment its timed phase ends and before it
    touches a PMON register.  -> (rc, kept_stdout, window_seconds).

    perf is a sibling process, so nothing about the binary's own lifetime can
    clobber the counters after the window closes.

    THE READ LOOP HAS A DEADLINE, and it needs one.  A plain `for raw in
    p.stdout:` blocks forever, so `p.wait(timeout=...)` below is unreachable
    until the child has already exited -- the timeout would be dead code for the
    one case it exists for.  This matters most for a device cell: `tgen_run`
    aborts a stuck task after 5 s and `dev_measure_page` ignores the return
    code, so a wedged DCOH turns one cell into `--tests` x 5 s while this
    process holds the box-wide rig lock, the cpufreq pin and the uncore pin.
    On expiry the child gets SIGTERM first, so `cacheline_state_latency`'s own
    handler still puts MSR 0x1a4 and the governors back, and only then SIGKILL.
    The non-zero rc is what makes the ds's two-device-failures ladder fire.
    """
    perf = open_perf_window(a, out, events=events)
    t0 = time.monotonic()
    window, kept, closed, rc = None, [], False, None
    p = None
    try:
        p = subprocess.Popen(inner, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        fd = p.stdout
        with open(out / "run.log", "wb") as lf:
            while True:
                left = a.timeout - (time.monotonic() - t0)
                if left <= 0:
                    print(f"    TIMEOUT after {a.timeout}s -- terminating", flush=True)
                    break
                r, _w, _x = select.select([fd], [], [], min(left, 1.0))
                if not r:
                    if p.poll() is not None:
                        break                     # exited between reads
                    continue
                raw = fd.readline()
                if not raw:
                    break                         # EOF: the child closed stdout
                lf.write(raw)
                line = raw.decode("utf-8", "replace")
                kept.append(line)
                if not closed and line.startswith("CASE case="):
                    window = time.monotonic() - t0
                    close_perf_window(perf); closed = True
        if p.poll() is None:
            p.terminate()                         # SIGTERM: its restore runs
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
        rc = p.wait(timeout=30)
    finally:
        if not closed:
            # the binary died before printing CASE: close the window anyway, so
            # the run leaves a readable (if useless) perf.csv rather than none.
            window = window or (time.monotonic() - t0)
            close_perf_window(perf)
    return (rc if rc is not None else -1), "".join(kept), window


def run_arm_a(a, man, save, cell, rep, run_dir):
    cid, mode = cell["id"], cell["mode"]
    out = run_dir / "raw" / "armA" / cid / f"r{rep}"
    out.mkdir(parents=True, exist_ok=True)
    if (out / "meta.json").exists() and not a.force:
        print(f"    [armA {cid} r{rep}] done, skipped", flush=True)
        return 0
    clear_freeze(a)
    _swp.enable_bar(a.bdf)
    cmd = perf_wrap(out / "perf.csv", arm_a_cmd(a, cell))
    t0 = time.time()
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout)
    wall = time.time() - t0
    (out / "stdout.txt").write_text(p.stdout)
    (out / "stderr.txt").write_text(p.stderr)
    ops, dev_ns = 0, -1.0
    for line in p.stdout.splitlines():
        if line.strip().isdigit():
            ops = int(line.strip())
    for line in p.stderr.splitlines():
        if line.startswith("# mode="):
            for tok in line.split():
                if tok.startswith("dev_avg_ns="):
                    dev_ns = float(tok.split("=", 1)[1])
    (out / "meta.json").write_text(json.dumps(
        {"ops": ops, "window_s": round(wall, 3), "dev_avg_ns": dev_ns,
         "mode": mode, "rep": rep, "rc": p.returncode,
         "cpu_socket": cell["cpu"], "node": cell["node"]}, indent=1))
    man["rc"].setdefault(f"armA/{cid}", {})[f"r{rep}"] = p.returncode
    man.setdefault("seconds", {}).setdefault(f"armA/{cid}", {})[f"r{rep}"] = round(wall)
    save()
    print(f"    [armA {cid} r{rep}] rc={p.returncode} ops={ops} {round(wall)} s "
          f"dev_ns={dev_ns:.1f}", flush=True)
    return p.returncode


def run_ambient(a, man, save, rep, run_dir, seconds, sub="armB_perf", events=None):
    """A matched-duration idle bracket beside phase 3.  Not a ds cell: it is
    what makes the phase-3 ratios readable, because that window is not
    normalised by a clean op count.

    `sub` and `events` are the d2c_witness reuse (see perf_wrap); their
    defaults are this experiment's own values."""
    out = run_dir / "raw" / sub / "AMB" / f"r{rep}"
    out.mkdir(parents=True, exist_ok=True)
    t0 = time.time()
    perf = open_perf_window(a, out, events=events)
    time.sleep(max(0.5, seconds))
    close_perf_window(perf)
    (out / "meta.json").write_text(json.dumps(
        {"ops": 0, "window_s": round(time.time() - t0, 3), "kind": "ambient",
         "matched_to_s": round(seconds, 3)}, indent=1))
    save()


def main(argv=None):
    a = parse_args(argv)
    sel = [c.strip() for c in a.cells.split(",") if c.strip()]
    cell_list = [c for c in cells.CELLS_B if not sel or c["id"] in sel]
    if not cell_list:
        die("no ARM_B cells selected")
    run_id = a.run_id or datetime.datetime.now().strftime("%Y%m%d_%H%M")
    run_dir = pathlib.Path(a.out_dir) / run_id

    if a.dry_run:
        plan = {"run_dir": str(run_dir), "phases": a.phase,
                "armB": [c["id"] for c in cell_list], "reps": a.reps,
                "armA": [c["id"] for c in cells.CELLS_A], "phase3": cells.PHASE3_CELLS}
        print(json.dumps(plan, indent=1))
        for cell in cell_list:
            print(" ".join(binary_cmd(a, cell, run_dir / "raw/armB" / cell["id"] / "r1")))
        for c in cells.CELLS_A:
            print(" ".join(perf_wrap(run_dir / "raw/armA" / c["id"] / "r1/perf.csv", arm_a_cmd(a, c))))
        for cid in cells.PHASE3_CELLS:
            cell = cells.cell_b(cid)
            print(" ".join(perf_wrap(run_dir / "raw/armB_perf" / cid / "r1/perf.csv",
                                     binary_cmd(a, cell, run_dir / "raw/armB_perf" / cid / "r1",
                                                phase3=True))))
        return 0

    if os.geteuid() != 0:
        die("needs root (sudo python3 run_d2c_return_path.py ...)")
    os.chdir(REPO)
    run_dir.mkdir(parents=True, exist_ok=True)
    rig = rig_check(a)
    rig_fd, rig_hist = take_rig_lock(run_id)
    rig["rig_lock"] = RIG_LOCK
    rig["rig_lock_history_when_taken"] = rig_hist.splitlines()
    lock = pathlib.Path(a.out_dir) / ".rig.lock"
    lock.write_text(f"pid={os.getpid()} who=d2c_return_path run={run_id} "
                    f"start={datetime.datetime.now().isoformat()}\n")

    man = dict(run_id=run_id, argv=sys.argv, args=vars(a), hostname=socket.gethostname(),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True,
                                      text=True).stdout.strip(),
               start=datetime.datetime.now().isoformat(),
               cells_b=cell_list, cells_a=cells.CELLS_A,
               phase3_cells=cells.PHASE3_CELLS, m2m_events=cells.M2M_EVENTS,
               cha_events=cells.CHA_EVENTS,
               bdf=a.bdf, cha_pin=a.cha_pin, cha_bucket=a.cha_bucket,
               rig=rig, rc={})

    # A --phase re-run writes into an EXISTING run directory, and a plain
    # overwrite would throw away the provenance of the phases it is not
    # re-running (measured the hard way on v1_20260904: a `--phase 3` rerun left
    # a manifest describing 6 cells out of 66).  Carry the previous manifest's
    # per-cell rc/seconds forward, and keep the previous manifest itself under
    # `superseded` so nothing is silently lost.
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
        mpath.write_text(json.dumps(man, indent=1))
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
            print("== phase 0: dry-run every cell ==", flush=True)
            phase0(a, run_dir, cell_list)

        if 1 in a.phase:
            print("== phase 1: ARM_B (latency 2x2 + forward baselines) ==", flush=True)
            for rep in range(1, a.reps + 1):
                for cell in cell_list:
                    rc = run_binary(a, man, save, cell, rep, run_dir, "armB", phase3=False)
                    if rc != 0 and cell["op_node"] == "CXL":
                        dev_fail += 1
                        if dev_fail >= 2:
                            die("STOP: two consecutive device-cell failures (ds §9.4)")
                        _swp.reset_tgen(a)
                    elif rc == 0:
                        dev_fail = 0

        if 2 in a.phase:
            print("== phase 2: ARM_A (D2C refusal count) ==", flush=True)
            pf = prefetch_off((a.op_cpu_s1, a.cosharer_s1))
            man["arm_a_msr_1a4_as_found"] = {str(k): v for k, v in pf.items()}
            save()
            try:
                for rep in range(1, a.reps + 1):
                    for c in cells.CELLS_A:
                        rc = run_arm_a(a, man, save, c, rep, run_dir)
                        if rc != 0 and mode.startswith("dev"):
                            dev_fail += 1
                            if dev_fail >= 2:
                                die("STOP: two consecutive device-cell failures (ds §9.4)")
                            _swp.reset_tgen(a)
                        elif rc == 0:
                            dev_fail = 0
            finally:
                prefetch_restore(pf)

        if 3 in a.phase:
            print("== phase 3: ARM_B B1/B2 with the M2M bracket outside ==", flush=True)
            for rep in range(1, a.reps + 1):
                secs = 0.0
                for cid in cells.PHASE3_CELLS:
                    if sel and cid not in sel:
                        continue
                    run_binary(a, man, save, cells.cell_b(cid), rep, run_dir,
                               "armB_perf", phase3=True)
                    mp = run_dir / "raw" / "armB_perf" / cid / f"r{rep}" / "meta.json"
                    if mp.exists():
                        secs = max(secs, json.loads(mp.read_text()).get("window_s") or 0.0)
                # the ambient bracket must be the SAME LENGTH as the cell windows
                # it is subtracted from, or the subtraction is not a subtraction.
                if secs:
                    run_ambient(a, man, save, rep, run_dir, secs)
    finally:
        _swp.restore_uncore(prev_unc)
        _swp.restore_governors(prev_gov)
        clear_freeze(a)          # ds §9.7: never leave the uncore frozen
        man.setdefault("uncore_0x620", {})["restored"] = {
            str(n): subprocess.run(["rdmsr", "-p", str(n), "0x620"],
                                   capture_output=True, text=True).stdout.strip()
            for n in sorted(prev_unc)}
        man["msr_1a4_after_run"] = sorted(set(subprocess.run(
            ["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()))
        man["freeze_0x2ff0_after_run"] = read_freeze(a)
        man["end"] = datetime.datetime.now().isoformat()
        save()
        lock.unlink(missing_ok=True)
        os.close(rig_fd)
    if not a.no_reduce:
        red.reduce(run_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
