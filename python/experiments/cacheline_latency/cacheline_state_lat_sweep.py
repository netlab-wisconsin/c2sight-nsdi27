#!/usr/bin/env python3
"""cacheline_state_lat_sweep.py — expand the v1 baseline matrix, launch
bin/cacheline_state_latency once per corner (timed phase + oq3 4-pass WORK-IDLE
CHA PMON), aggregate per-case artifacts. Mirrors python/experiments/coh_matrix/coh_matrix.py."""
import argparse, csv, datetime, os, pathlib, re, select, statistics, subprocess, sys, time

HOMES        = ("S0", "S1", "HDM")
START_NODES  = ("S0", "S1", "CXL")
OP_NODES     = ("S0", "S1", "CXL")
START_STATES = ("I", "S", "E", "M")   # default ships the honest S/E split; pass --start-states I,S/E,M for the legacy lumped axis
OPS          = ("R", "W")
STATE_TAG    = {"I": "I", "S/E": "SE", "S": "S", "E": "E", "M": "M", "Sd": "Sd"}
# "Sd" = Shared on the (host) start node WITH the device kept as a co-sharer in S
# (the honest-S construction minus the device flush). Opt-in: not in the default
# axis; request it via --start-states or --case.
# device cache-hint variants, only meaningful when op_node=CXL (the measured op).
DEV_RD_HINTS = ("nc", "shared", "owned")          # op=R  (nc=RdCurr, shared, owned)
DEV_WR_HINTS = ("nc", "owned", "nc_push")         # op=W  (nc=WR_NC, owned, nc_push=ItoMWr)
LEGACY_DEV_HINT = {"R": "shared", "W": "owned"}   # pre-variant device-corner defaults

# Figure keys, same order/names the C binary emits on its PMON line.
PMON_FIGS = [
    "snoops_sent_bcst_local","snoops_sent_bcst_remote","snoops_sent_direct_local","snoops_sent_direct_remote",
    "dir_lookup_snp","dir_lookup_nosnp","osb_bcst","snoops_sent_all",
    "hitme_miss","hitme_hit","snoop_resp_lnd","dir_update",
    "req_rd_local","req_rd_remote","req_wr_local","req_wr_remote",
    # LLC_LOOKUP cache-state split (event 0x34, any-request filter). LLC data-array
    # state the line was found in, plus the snoop-filter (SF) state for lines held
    # only in a core's private L1/L2. SF_H = HitMe (cross-socket directory cache).
    "llc_s","llc_m","llc_e","llc_f",
    "sf_s","sf_e","sf_h",
    # DIR_UPDATE pipe split (HA = home-service path, TOR = remote-C2C-forward path)
    # + HitMe directory-cache upgrades (SHARED / on-RdInvOwn). dir_update_ha +
    # dir_update_tor should ~= the combined dir_update figure above.
    "dir_update_ha","dir_update_tor","hitme_upd_shared","hitme_upd_rdinvown",
    # TOR_INSERTS (event 0x35) iA-core breakdown: LLC hit vs miss, and miss split
    # by opcode (demand-read vs RFO/store). tor_ia_hit+tor_ia_miss = total iA inserts.
    "tor_ia_hit","tor_ia_miss","tor_ia_miss_drd","tor_ia_miss_rfo",
    # TOR_INSERTS by SOURCE QUEUE (umask[15:8]): io=IIO/IOSF (CXL device path),
    # rrq=remote-socket reads (UPI), ipq=remote-socket snoops, all=every source.
    # The iA figures above are the core source only; these catch a device's
    # coherent D2H request as it lands at the home CHA (rd_curr_host_handling.md).
    "tor_io","tor_rrq","tor_ipq","tor_all",
    # PASS_J/K TOR occupancy (Little's law: occ/ins x uncore_period = home/req
    # residency). Pair occ+ins from the SAME pass; tor_clk_* is CLOCKTICKS for the
    # uncore-period conversion. PASS_J = iA demand-read miss (requester/local home);
    # PASS_K = RRQ RdData (remote home arriving over UPI).
    "tor_occ_drd","tor_ins_drd","tor_clk_ia",
    "tor_occ_rrq","tor_ins_rrq","tor_clk_rrq",
    # PASS_N device TOR occupancy: the CXL.cache D2H request's own entry at the
    # home CHA (PRQ_NON_IOSF), plus PASS_O's PRQ ingress rejects beside it --
    # a residency is only one entry's lifetime while inserts are ~1/op and the
    # three reject counters are 0 (wowrinvf_breakdown.md s10).
    "tor_occ_prq","tor_ins_prq","tor_clk_prq",
    "prq0_rej","prq1_rej","rxc_ins_prq","rxc_ins_prqrej",
    # PASS_P/Q/R, added 2026-09-03 for breakdown_tor_residency: the three
    # residency classes PASS_J/K could not reach. P = RRQ at ANY opcode (the far
    # home's entry on a Path-4 write, which PASS_K's RdData filter misses);
    # Q = EVERY iA request, hit and miss (a read that hits the snoop filter is
    # not a demand-read MISS, which is why the Path-1 host bars had no
    # residency); R = IPQ, the holder socket's incoming snoop.
    "tor_occ_rrq_any","tor_ins_rrq_any","tor_clk_rrqa",
    "tor_occ_ia_any","tor_ins_ia_any","tor_clk_iaa",
    "tor_occ_ipq","tor_ins_ipq","tor_clk_ipq",
    # PASS_L CHA->local-iMC issued reads/writes: the most direct "did this line touch
    # local DRAM" signal (the M2M/iMC demand-read proxy for events 7/8/9). A request
    # that hits cache/directory never reaches here.
    "imc_reads","imc_writes",
    # PASS_M demand-read (DRd) miss split by HOME locality (local DRAM vs remote/UPI).
    # loc/rem constants are verbatim-correct (the field-name inversion is pre-baked).
    "tor_drd_miss_local","tor_drd_miss_remote","tor_drd_miss_any",
    # M2M IMC_READS (PCICFG, event 0x24 .ALL): socket-level "mesh side issued a
    # read to the iMC" — the live DRAM-read count (the CHA proxy imc_reads above
    # is dead on this SPR; iMC CAS adds scrub). Socket-global like the old batch
    # columns, NOT per-CHA; pass-independent, sampled on every (pass,rep) window.
    # m2m_wr = IMC_WRITES 0x25 (umask 0x1810, calibrated vs CAS.WR 2026-07-16).
    "m2m_rd","m2m_wr",
    # iMC CAS_COUNT views (perf_event_open, uncore_imc event=0x05): RD 0xcf, WR
    # 0xf0, RD_UNDERFILL 0xc4. One 64 B demand read = ONE read CAS on this box;
    # RD includes underfill reads (the read half of a partial-write RMW, e.g.
    # the posted dir/ECC-update write re-reading the line) — rd_uf isolates
    # exactly those, so imc_cas_rd − m2m_rd ≈ imc_cas_rd_uf on dir-writing
    # corners. All include scrub ambient. Same freeze-window gating.
    "imc_cas_rd","imc_cas_wr","imc_cas_rd_uf",
]
# Each figure is emitted three ways: <fig> (both sockets), <fig>_s0 (socket-0
# CHAs), <fig>_s1 (socket-1 CHAs). The _s0/_s1 split marks the SOURCE socket of
# each count. Interleaved (both, s0, s1) so the CSV/chart keep them adjacent.
PMON_FIG_COLS = [c for f in PMON_FIGS for c in (f, f + "_s0", f + "_s1")]

def case_name(home, snode, state, onode, op, dev_hint=None):
    tag = f"{onode}_{op}"
    if onode == "CXL" and dev_hint:        # device op carries its cache-hint variant
        tag += f"-{dev_hint}"
    return f"{home}.{snode}_{STATE_TAG[state]}.{tag}"

def parse_args():
    ap = argparse.ArgumentParser(description="cacheline state latency + PMON sweep")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default="log")
    ap.add_argument("--homes",        default=",".join(HOMES))
    ap.add_argument("--start-nodes",  default=",".join(START_NODES))
    ap.add_argument("--op-nodes",     default=",".join(OP_NODES))
    ap.add_argument("--start-states", default=",".join(START_STATES))
    ap.add_argument("--ops",          default=",".join(OPS))
    ap.add_argument("--case", action="append", default=None, help="explicit case name(s), comma-joined")
    ap.add_argument("--tests", type=int, default=64)
    ap.add_argument("--dev-tests", type=int, default=64,
                    help="--tests value for device cells (op_node=CXL). With serialized batch "
                         "mode (--dev-batch on) each page is timed as one batch, so device ops "
                         "are fast enough to run the same 64 samples as host cells and still fit "
                         "the PMON 4-pass replay inside --timeout. Host cells use --tests.")
    ap.add_argument("--iters", type=int, default=64)
    ap.add_argument("--seed",  type=int, default=0)
    ap.add_argument("--pmon-reps", type=int, default=5)
    ap.add_argument("--pmon-raw", action="store_true")
    ap.add_argument("--cha-bucket", type=int, default=None, help="measure N same-home-CHA lines/window (single-CHA SNR boost)")
    ap.add_argument("--pmon-trim", type=int, default=None, help="calib stats: drop top/bottom N%% of reps (binary default 10)")
    ap.add_argument("--pmon-cha-calib", action="store_true",
                    help="also report a calibrated fixed home-CHA column (vote-across-figures, "
                         "home-socket-constrained) next to the per-rep-argmax top1")
    ap.add_argument("--trace", action="store_true",
                    help="capture the HDM+TGEN unified event trace per corner "
                         "(writes <run_dir>/raw/<corner>/trace_<corner>.csv). "
                         "Use to see HDM DRAM access order/time/count; latency "
                         "numbers are unchanged.")
    ap.add_argument("--sweep-mode", choices=("random","scan"), default="scan")
    ap.add_argument("--cpu-s0", type=int, default=0)
    ap.add_argument("--cpu-s1", type=int, default=32)
    ap.add_argument("--op-cpu-s0", type=int, default=-1,
                    help="run the HOST op on this core when op_node=S0 (default -1 = same core as "
                         "the construction keeper cpu_s0). Use a distinct same-socket core to measure "
                         "real cross-core latency instead of a same-core L1/L2 hit.")
    ap.add_argument("--op-cpu-s1", type=int, default=-1,
                    help="run the HOST op on this core when op_node=S1 (default -1 = same core as cpu_s1)")
    ap.add_argument("--node-s0", type=int, default=0)
    ap.add_argument("--node-s1", type=int, default=1)
    ap.add_argument("--multi-page", action="store_true")
    ap.add_argument("--full", action="store_true", help="(now default in the binary)")
    ap.add_argument("--no-full", action="store_true", help="trim PASS_A/D (snoops_sent splits + req_*)")
    ap.add_argument("--timeout", type=int, default=900, help="per-case seconds")
    ap.add_argument("--prefetch", choices=("on","off"), default="off")
    ap.add_argument("--s-construct", choices=("device","evict","two_core","mature"), default=None,
                    help="host-S build passthrough to the binary (binary default: two_core)")
    ap.add_argument("--thrash-mb", type=int, default=None,
                    help="evict/mature construction: per-socket LLC-drop buffer MB (binary default 64)")
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--hdm-node", type=int, default=-1)
    ap.add_argument("--dev-rd-hint", choices=("nc","shared","owned"), default="shared",
                    help="single device read hint (one-element alias for --dev-rd-hints)")
    ap.add_argument("--dev-wr-hint", choices=("nc","owned","nc_push"), default="owned",
                    help="single device write hint (one-element alias for --dev-wr-hints)")
    ap.add_argument("--dev-rd-hints", default=",".join(DEV_RD_HINTS),
                    help="comma list of device READ hints swept when op_node=CXL, op=R "
                         "(subset of nc,shared,owned; default all three)")
    ap.add_argument("--dev-wr-hints", default=",".join(DEV_WR_HINTS),
                    help="comma list of device WRITE hints swept when op_node=CXL, op=W "
                         "(subset of nc,owned,nc_push; default all three)")
    ap.add_argument("--dev-access", choices=("scan","random"), default="scan",
                    help="device batched access pattern for device cells (op_node=CXL): "
                         "scan = sequential stride walk (today's behaviour); random = LFSR "
                         "permutation that defeats stride/stream prediction and row-buffer reuse. "
                         "Needs the random-mode bitstream + C harness; the C binary falls back to "
                         "scan (TIMESTAMP guard) on an old image. Inert at the default (scan).")
    ap.add_argument("--dev-gap", type=int, default=0,
                    help="PLD-clock idle cycles inserted between serialized device ops "
                         "(latency-counter frozen during the gap); 0 = back-to-back (default). "
                         "Kills temporal warm-up (DRAM row close / predictor cool-down) between "
                         "ops; meaningful in both scan and random modes.")
    ap.add_argument("--max-consecutive-hang", type=int, default=5,
                    help="abort the sweep after this many device corners hang (timeout) in a row, "
                         "even after --reset-only recovery (the IP is deeply wedged)")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--resume", default=None, metavar="RUN_DIR",
                    help="resume an existing run dir: skip already-done cases, run the rest, "
                         "regenerate complete summaries. Test params are recovered from the dir.")
    ap.add_argument("--force-rerun", action="store_true",
                    help="with --resume, re-run every case even if already done")
    ap.add_argument("--rerun", default=None, metavar="RUN_DIR",
                    help="re-measure ONLY the --case corner(s) inside an existing run dir, "
                         "overwrite their artifacts, and merge them back into the run's summaries "
                         "(every other corner is kept as-is). Requires --case. Params are recovered "
                         "from the run; each reran corner reuses its original tests/iters unless you "
                         "pass --tests/--dev-tests/--iters.")
    ap.add_argument("--keep-debug-log", action="store_true",
                    help="keep [..:dbg] tgen per-op debug lines in run.log (default: drop them; "
                         "they bloat device-case logs to ~500MB and filled the disk)")
    args = ap.parse_args()
    # singular --dev-rd-hint/--dev-wr-hint are one-element aliases; the plural list
    # wins if both are given explicitly.
    if _cli_flag(("--dev-rd-hint",)) and not _cli_flag(("--dev-rd-hints",)):
        args.dev_rd_hints = args.dev_rd_hint
    if _cli_flag(("--dev-wr-hint",)) and not _cli_flag(("--dev-wr-hints",)):
        args.dev_wr_hints = args.dev_wr_hint
    return args

def parse_case(cn):
    home, rest = cn.split(".", 1)
    seg1, seg2 = rest.split(".")
    snode, stag = seg1.split("_")
    onode, optok = seg2.split("_", 1)
    op, _, hint = optok.partition("-")          # "W-nc_push" -> op="W", hint="nc_push"
    dev_hint = None
    if onode == "CXL":                          # legacy unsuffixed name -> old default
        dev_hint = hint or LEGACY_DEV_HINT.get(op)
    inv = {v: k for k, v in STATE_TAG.items()}
    return (home, snode, inv[stag], onode, op, dev_hint)

def build_matrix(args):
    if args.case:
        for chunk in args.case:
            for cn in (x.strip() for x in chunk.split(",") if x.strip()):
                yield parse_case(cn)
        return
    homes=[x for x in args.homes.split(",") if x]; snodes=[x for x in args.start_nodes.split(",") if x]
    onodes=[x for x in args.op_nodes.split(",") if x]; states=[x for x in args.start_states.split(",") if x]
    ops=[x for x in args.ops.split(",") if x]
    rd_hints=[x for x in args.dev_rd_hints.split(",") if x]
    wr_hints=[x for x in args.dev_wr_hints.split(",") if x]
    for home in homes:
        for sn in snodes:
            for ss in states:
                # start_state=I has no start_node: the seed is just a CLFLUSH of
                # an already-uncached line (seed_line ST_I), so the three snode
                # variants are the same measurement (verified: all 30 home/op
                # cells agree within noise, identical h2d). Sweep I once, under
                # the first start_node, instead of three identical corners.
                if ss == "I" and sn != snodes[0]:
                    continue
                for on in onodes:
                    for op in ops:
                        if on == "CXL":              # device op fans out over its hints
                            for h in (rd_hints if op == "R" else wr_hints):
                                yield (home, sn, ss, on, op, h)
                        else:                        # host op: no cache hint
                            yield (home, sn, ss, on, op, None)

MARKER_PREFIXES = ("CASE case=", "PMON case=", "CLST case=", "WARN", "ERROR")

def eff_tests(args, op_node):
    """Device cells (device op) run with --dev-tests; host cells with --tests."""
    return args.dev_tests if op_node == "CXL" else args.tests

def looks_like_case(name):
    try: parse_case(name); return True
    except Exception: return False

def corner_dir(run_dir, cn):
    """Per-corner artifact dir. Raw corner dirs live under <run_dir>/raw/ so the
    run root stays readable (summaries, plots/, analysis/). Reads fall back to
    the legacy flat layout (<run_dir>/<cn>) so pre-raw/ runs still resume/rerun/
    aggregate; a corner present in neither is created under raw/."""
    raw = os.path.join(run_dir, "raw", cn)
    if os.path.isdir(raw):
        return raw
    legacy = os.path.join(run_dir, cn)
    if os.path.isdir(legacy):
        return legacy
    return raw

def existing_cases_ordered(run_dir):
    """Every corner already present in a run, in the run's canonical row order
    (from case_summary.csv when available, else sorted dir names). Used by --rerun
    so a partial re-measurement re-aggregates the WHOLE run, not just the reran cell."""
    order = []
    csv_path = os.path.join(run_dir, "case_summary.csv")
    if os.path.isfile(csv_path):
        try:
            with open(csv_path, newline="") as f:
                for r in csv.DictReader(f):
                    cn = (r.get("case") or "").strip()
                    if cn and cn not in order and looks_like_case(cn): order.append(cn)
        except OSError: pass
    for base in (os.path.join(run_dir, "raw"), run_dir):
        if not os.path.isdir(base):
            continue
        for d in sorted(os.listdir(base)):
            if d not in order and os.path.isdir(os.path.join(base, d)) and looks_like_case(d):
                order.append(d)
    return [parse_case(cn) for cn in order]

def _cli_flag(flags):
    """True if any of `flags` was passed explicitly on the command line."""
    return any(a == f or a.startswith(f + "=") for a in sys.argv[1:] for f in flags)

def stream_subprocess(cmd, runlog_path, timeout, keep_debug):
    """Run cmd, streaming stdout+stderr to runlog_path line-by-line. Drops tgen
    '[..:dbg]' debug lines unless keep_debug (they bloat device logs to ~500MB and
    are never needed for aggregation). Returns (rc, kept_text) where kept_text holds
    only the non-debug lines (small) so we never buffer a 500MB log in RAM."""
    kept, dropped = [], 0
    with open(runlog_path, "wb") as lf:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        start = time.monotonic(); timed_out = False
        def emit(b):
            nonlocal dropped
            if (not keep_debug) and (b":dbg]" in b):
                dropped += 1; return
            lf.write(b)
            if len(kept) < 200000:
                kept.append(b.decode("utf-8", "replace"))
        try:
            while True:
                remaining = timeout - (time.monotonic() - start)
                if remaining <= 0:
                    timed_out = True; break
                r, _, _ = select.select([p.stdout], [], [], min(remaining, 1.0))
                if r:
                    line = p.stdout.readline()
                    if not line:
                        break  # EOF
                    emit(line)
                elif p.poll() is not None:
                    for line in p.stdout:  # drain
                        emit(line)
                    break
        finally:
            if timed_out:
                p.kill()
                try: p.wait(timeout=5)
                except Exception: pass
        if dropped and not keep_debug:
            lf.write(b"(dropped %d :dbg] debug lines)\n" % dropped)
        if timed_out:
            kept.append("\n(timed out)\n"); rc = -1
        else:
            rc = p.wait()
    return rc, "".join(kept)

def enable_bar(bdf):
    """Set PCIe COMMAND = Memory-Space + Bus-Master (0x006). MMIO/DMA to the FPGA
    BAR silently fail until this is set, and a PCIe reset / remove+rescan clears it
    back to 0 — so the sweep owns it (at startup AND after every reset_tgen). Without
    it, every device/HDM corner (and host-S, which builds S via the device) fails
    rc=1 at the [sanity] PCIe-COMMAND check. Best-effort; never crash the sweep."""
    try:
        r = subprocess.run(["sudo", "setpci", "-s", bdf, "COMMAND=0x006"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                           text=True, timeout=15)
        cur = subprocess.run(["sudo", "setpci", "-s", bdf, "COMMAND"],
                            stdout=subprocess.PIPE, text=True, timeout=15).stdout.strip()
        print(f"    BAR: PCIe COMMAND -> 0x{cur} (MSE+BME)"
              + ("" if r.returncode == 0 else " (setpci warned)"), flush=True)
    except Exception as e:
        print(f"    BAR: enable failed: {e} (device corners may fail)", flush=True)

def reset_tgen(args):
    """Run the tgen recovery ladder (CXL Reset -> PCIe Reset -> sysfs remove+rescan)
    to unwedge the IP after a device corner hangs. Best-effort: a failed/absent reset
    binary must never crash the sweep."""
    cmd = ["sudo", os.path.join(args.bin_dir, "tgen_test"), args.bdf, "--reset-only"]
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           text=True, timeout=180)
        print(f"    reset-only rc={r.returncode}"
              + ("" if r.returncode == 0 else " (continuing anyway)"), flush=True)
    except Exception as e:
        print(f"    reset-only failed to launch: {e} (continuing anyway)", flush=True)
    enable_bar(args.bdf)   # the reset ladder clears COMMAND -> re-arm the BAR

def dev_access_args(args):
    """Device-access flags for the C binary, emitted PER-FLAG only when non-default.
    A default sweep (scan, gap 0) passes nothing new, so it stays byte-identical and
    runs against the pre-random-mode C binary; --dev-access random / --dev-gap >0 are
    the only opt-ins that add flags. The C binary acts on them only for device cells."""
    out = []
    if args.dev_access != "scan": out += ["--dev-access", args.dev_access]
    if args.dev_gap != 0:         out += ["--dev-gap", str(args.dev_gap)]
    return out

def run_case(args, cell, run_dir, tests=None, iters=None):
    home, sn, ss, on, op, dh = cell
    cn = case_name(home, sn, ss, on, op, dh)
    case_dir = corner_dir(run_dir, cn)
    pathlib.Path(case_dir).mkdir(parents=True, exist_ok=True)
    n_tests = tests if tests is not None else eff_tests(args, on)
    n_iters = iters if iters is not None else args.iters
    cmd = ["sudo", os.path.join(args.bin_dir, "cacheline_state_latency"),
        "--home", home, "--start-node", sn, "--start-state", ss, "--op-node", on, "--op", op,
        "--tests", str(n_tests), "--iters", str(n_iters), "--seed", str(args.seed),
        "--pmon-reps", str(args.pmon_reps),
        "--cpu-s0", str(args.cpu_s0), "--cpu-s1", str(args.cpu_s1),
        "--node-s0", str(args.node_s0), "--node-s1", str(args.node_s1),
        "--out-dir", case_dir]
    # optional: run the host op on a distinct same-socket core (avoid the same-core
    # L1/L2-hit artifact on diagonal start_node==op_node corners). Device ops (CXL) ignore it.
    op_cpu = args.op_cpu_s0 if on == "S0" else args.op_cpu_s1 if on == "S1" else -1
    if op_cpu >= 0:
        cmd += ["--op-cpu", str(op_cpu)]
    cmd += ["--sweep-mode", args.sweep_mode]
    if args.pmon_raw:          cmd.append("--pmon-raw")
    if args.pmon_cha_calib:    cmd.append("--pmon-cha-calib")
    if args.pmon_trim is not None: cmd += ["--pmon-trim", str(args.pmon_trim)]
    if args.cha_bucket is not None: cmd += ["--cha-bucket", str(args.cha_bucket)]
    if args.trace:             cmd.append("--trace")
    if args.multi_page or n_iters > 64: cmd.append("--multi-page")  # iters>64 needs multi-page (no-reuse rule)
    if args.no_full:           cmd.append("--no-full")
    elif args.full:            cmd.append("--full")
    cmd += ["--prefetch", args.prefetch]
    if args.s_construct: cmd += ["--s-construct", args.s_construct]
    if args.thrash_mb is not None: cmd += ["--thrash-mb", str(args.thrash_mb)]
    # device op carries this corner's cache-hint variant; the irrelevant direction
    # keeps the default (unused by the C binary for the non-matching op).
    rd_hint = dh if (on == "CXL" and op == "R" and dh) else args.dev_rd_hint
    wr_hint = dh if (on == "CXL" and op == "W" and dh) else args.dev_wr_hint
    cmd += ["--bdf", args.bdf, "--dev-rd-hint", rd_hint, "--dev-wr-hint", wr_hint]
    if args.hdm_node >= 0: cmd += ["--hdm-node", str(args.hdm_node)]
    cmd += dev_access_args(args)   # opt-in random walk / inter-op gap (no-op at defaults)
    runlog = os.path.join(case_dir, "run.log")
    rc, out = stream_subprocess(cmd, runlog, args.timeout, args.keep_debug_log)
    # persist a compact markers.txt so a future resume need not re-read run.log
    marks = [l for l in out.splitlines() if l.startswith(MARKER_PREFIXES)]
    if marks:
        with open(os.path.join(case_dir, "markers.txt"), "w") as mf:
            mf.write("\n".join(marks) + "\n")
    return rc, out, case_dir

# ---- resume support -------------------------------------------------------

def last_nonempty_line(path):
    last = ""
    try:
        with open(path, errors="replace") as f:
            for line in f:
                if line.strip(): last = line.strip()
    except OSError:
        return ""
    return last

def case_is_done(case_dir):
    """A case is done iff it has a non-empty latencies.csv AND a result.rpt whose
    last line is DONE (the C binary writes DONE last). Truncated/disk-full cases
    have an empty result.rpt or no DONE, so they re-run."""
    lat = os.path.join(case_dir, "latencies.csv")
    if not (os.path.isfile(lat) and os.path.getsize(lat) > 0):
        return False
    rpt = os.path.join(case_dir, "result.rpt")
    return os.path.isfile(rpt) and os.path.getsize(rpt) > 0 and last_nonempty_line(rpt) == "DONE"

def _scan_runlog_markers(path):
    keep = []
    try:
        with open(path, errors="replace") as f:
            for line in f:
                if line.startswith(("CASE case=", "PMON case=", "CLST case=")):
                    keep.append(line)
    except OSError:
        pass
    return "".join(keep)

def pmon_from_rpt(text):
    """Reconstruct the PMON figures (the 'both' column) from a result.rpt body,
    for done cases whose machine-readable run.log/markers were deleted."""
    d = {}
    m = re.search(r"pmon_reps=(\d+)", text);            d["pmon_reps"] = m.group(1) if m else "0"
    m = re.search(r"samples=(\d+)/window", text) or re.search(r"timed:\s*samples=(\d+)", text)
    d["replay_samples"] = m.group(1) if m else "0"
    for fig in PMON_FIGS:
        # result.rpt row: "<fig>  <S0>  <S1>  <both>", each "mean[min,max]".
        # Keep the full mean[min,max] token (the CSV now carries the spread).
        m = re.search(r"^\s*" + re.escape(fig) + r"\s+(\S+)\s+(\S+)\s+(\S+)", text, re.M)
        d[fig]         = m.group(3) if m else "0"
        d[fig + "_s0"] = m.group(1) if m else "0"
        d[fig + "_s1"] = m.group(2) if m else "0"
    m = re.search(r"home CHA.*?:\s*S(\d+)\s+CHA(\d+)\s*=\s*([\d.]+)", text)
    if m:
        d["top_socket"], d["top_cha"], d["top_cha_net"] = m.group(1), m.group(2), m.group(3)
    else:
        d["top_socket"], d["top_cha"], d["top_cha_net"] = "-1", "-1", "0"
    return d

def clst_from_rpt(text):
    d = {k: "0" for k in ("h2d", "control", "td0", "td1", "th0", "th1")}
    m = re.search(r"MEASUREMENT h2d\s*=\s*(\d+)", text);  d["h2d"] = m.group(1) if m else "0"
    m = re.search(r"positive control\s*=\s*(\d+)", text); d["control"] = m.group(1) if m else "0"
    m = re.search(r"per-channel:\s*td0=(\d+)\s*td1=(\d+)\s*th0=(\d+)\s*th1=(\d+)", text)
    if m:
        d["td0"], d["td1"], d["th0"], d["th1"] = m.group(1), m.group(2), m.group(3), m.group(4)
    return d

def _overlay_rpt_minmax(pm, case_dir):
    """Marker/run.log PMON lines from the OLD binary carry bare means; the per-corner
    result.rpt carries mean[min,max]. Overlay the rpt spread onto any bare-mean figure
    so the CSV gets [min,max] without a hardware rerun. New-format markers already have
    [min,max] -> no-op. Figures absent from result.rpt (passes A/D without --full) stay
    as the marker mean."""
    figs = [k for k in PMON_FIG_COLS if str(pm.get(k, "")).strip()]
    if figs and all("[" in str(pm[k]) for k in figs):
        return pm  # already mean[min,max]
    rpt = os.path.join(case_dir, "result.rpt")
    if not os.path.isfile(rpt):
        return pm
    with open(rpt, errors="replace") as f:
        rd = pmon_from_rpt(f.read())
    for k in PMON_FIG_COLS:
        if "[" not in str(pm.get(k, "")) and "[" in str(rd.get(k, "")):
            pm[k] = rd[k]
    return pm

def load_done_case(case_dir):
    """Return (pmon_dict, clst_dict, source) for an already-done case, reconstructed
    from (in order of preference) markers.txt, a small run.log, or result.rpt."""
    mk = os.path.join(case_dir, "markers.txt")
    if os.path.isfile(mk) and os.path.getsize(mk) > 0:
        with open(mk) as f: s = f.read()
        if "PMON case=" in s:
            return _overlay_rpt_minmax(parse_pmon(s), case_dir), parse_clst(s), "markers"
    rl = os.path.join(case_dir, "run.log")
    if os.path.isfile(rl) and 0 < os.path.getsize(rl) < 8 * 1024 * 1024:  # small -> exact PMON line
        s = _scan_runlog_markers(rl)
        if "PMON case=" in s:
            return _overlay_rpt_minmax(parse_pmon(s), case_dir), parse_clst(s), "runlog"
    rpt = os.path.join(case_dir, "result.rpt")
    text = ""
    if os.path.isfile(rpt):
        with open(rpt, errors="replace") as f: text = f.read()
    return pmon_from_rpt(text), clst_from_rpt(text), "rpt"

def recover_params(run_dir, args):
    """Recover the original test params from case result.rpt headers so resumed
    cells match the original run. The `tests=` header records what the C binary
    was passed, which is --tests for host corners but --dev-tests for device
    (op_node=CXL) corners — recover the two from one rpt of each kind, never
    mixing them (a run with tests=512 dev_tests=256 must not resume host cells
    at 256). Returns a case name used for recovery, or None."""
    host_cn = dev_cn = None
    candidates = []
    for base in (os.path.join(run_dir, "raw"), run_dir):
        if os.path.isdir(base):
            candidates += [(cn, os.path.join(base, cn, "result.rpt"))
                           for cn in sorted(os.listdir(base))]
    for cn, rpt in candidates:
        if host_cn and dev_cn:
            break
        if not (os.path.isfile(rpt) and os.path.getsize(rpt) > 0):
            continue
        if not looks_like_case(cn):
            continue
        is_dev = parse_case(cn)[3] == "CXL"
        if dev_cn if is_dev else host_cn:
            continue  # already recovered this kind
        with open(rpt, errors="replace") as f:
            head = f.read(4000)
        def gi(pat, cur):
            m = re.search(pat, head); return int(m.group(1)) if m else cur
        if is_dev:
            args.dev_tests = gi(r"tests=(\d+)", args.dev_tests)
            dev_cn = cn
        else:
            args.tests = gi(r"tests=(\d+)", args.tests)
            host_cn = cn
        # shared params — identical in both kinds, applying twice is harmless
        args.iters = gi(r"iters=(\d+)", args.iters)
        args.seed  = gi(r"seed=(\d+)", args.seed)
        args.pmon_reps = gi(r"pmon_reps=(\d+)", args.pmon_reps)
        m = re.search(r"sweep=(\w+)", head)
        if m and m.group(1) in ("random", "scan"): args.sweep_mode = m.group(1)
        m = re.search(r"pmon_raw=(\d+)", head)
        if m and m.group(1) == "1": args.pmon_raw = True
        if "prefetchers DISABLED" in head:  args.prefetch = "off"
        elif "prefetchers ENABLED" in head: args.prefetch = "on"
        # device-access mode/gap: present only in rpts from the random-mode C binary;
        # absent -> leaves the scan/0 default, which is how that run actually behaved.
        m = re.search(r"dev_access=(scan|random)", head)
        if m: args.dev_access = m.group(1)
        m = re.search(r"dev_gap=(\d+)", head)
        if m: args.dev_gap = int(m.group(1))
        m = re.search(r"device hints:\s*rd=(\d+)\s*wr=(\d+)", head)
        if m:
            rdmap = {0: "nc", 1: "shared", 2: "owned"}; wrmap = {0: "nc", 1: "owned", 2: "nc_push"}
            args.dev_rd_hint = rdmap.get(int(m.group(1)), args.dev_rd_hint)
            args.dev_wr_hint = wrmap.get(int(m.group(2)), args.dev_wr_hint)
    return dev_cn or host_cn

def done_tests_iters(case_dir, def_tests, def_iters):
    """Recover the tests/iters an already-done case was actually run with (its CASE
    line / result.rpt header), so the summary reports its true sample count even when
    a re-resume uses different --dev-tests. Falls back to (def_tests, def_iters)."""
    for fn in ("markers.txt", "run.log", "result.rpt"):
        p = os.path.join(case_dir, fn)
        if not (os.path.isfile(p) and os.path.getsize(p) > 0):
            continue
        if fn == "run.log" and os.path.getsize(p) >= 8 * 1024 * 1024:
            text = _scan_runlog_markers(p)
        else:
            with open(p, errors="replace") as f: text = f.read()
        m = re.search(r"tests=(\d+)\s+iters=(\d+)", text)
        if m:
            return int(m.group(1)), int(m.group(2))
    return def_tests, def_iters

def pct(vals, q):
    if not vals: return 0.0
    s = sorted(vals); k = (len(s)-1)*q; lo=int(k); hi=min(lo+1,len(s)-1)
    return s[lo] + (s[hi]-s[lo])*(k-lo)

def case_stats(case_dir):
    # Latency is a valid measurement regardless of whether the read-back data
    # value matched the seed pattern, so timing from "valmismatch" rows is kept
    # in the latency stats; the count of such rows is reported separately as
    # "mismatches" rather than silently zeroing the case.
    f = os.path.join(case_dir, "latencies.csv"); ns=[]; mism=0
    if os.path.exists(f):
        with open(f, newline="") as fh:
            for row in csv.DictReader(fh):
                st = row.get("status")
                if st == "valmismatch": mism += 1
                if st in ("ok","dev","valmismatch"):
                    try: ns.append(float(row["latency_ns"]))
                    except (KeyError, ValueError): pass
    if not ns: return dict(samples=0, median_ns=0, p95_ns=0, p99_ns=0, min_ns=0, mismatches=mism)
    return dict(samples=len(ns), median_ns=statistics.median(ns),
                p95_ns=pct(ns,0.95), p99_ns=pct(ns,0.99), min_ns=min(ns), mismatches=mism)

def parse_pmon(out):
    for line in out.splitlines():
        if line.startswith("PMON case="):
            d = {}
            for t in line.split()[1:]:
                if "=" in t: k, v = t.split("=", 1); d[k] = v
            return d
    return {}

def write_case_summary(path, rows):
    cols = ["case","home","start_node","start_state","op_node","op","dev_hint",
            "tests","iters","samples","median_ns","p95_ns","p99_ns","min_ns","mismatches","rc","timing_source"]
    with open(path,"w",newline="") as f:
        w=csv.DictWriter(f,fieldnames=cols,extrasaction="ignore"); w.writeheader()
        for r in rows: w.writerow(r)

def write_pmon_summary(path, rows):
    cols = (["case","home","start_node","start_state","op_node","op","dev_hint","pmon_reps","replay_samples"]
            + PMON_FIG_COLS + ["top_socket","top_cha","top_cha_net","rc"])
    with open(path,"w",newline="") as f:
        w=csv.DictWriter(f,fieldnames=cols,extrasaction="ignore"); w.writeheader()
        for r in rows: w.writerow(r)

def parse_clst(out):
    for line in out.splitlines():
        if line.startswith("CLST case="):
            d={}
            for t in line.split()[1:]:
                if "=" in t: k,v=t.split("=",1); d[k]=v
            return d
    return {}

def write_clst_summary(path, rows):
    cols = ["case","home","start_node","start_state","op_node","op","dev_hint","h2d","control","td0","td1","th0","th1","rc"]
    with open(path,"w",newline="") as f:
        w=csv.DictWriter(f,fieldnames=cols,extrasaction="ignore"); w.writeheader()
        for r in rows: w.writerow(r)

STATE_FULL = {"I": "Invalid", "S/E": "S/E", "S": "Shared", "E": "Exclusive", "M": "Modified",
              "Sd": "Shared+devS"}

def _render_box(headers, rows):
    cols = len(headers)
    w = [len(h) for h in headers]
    for row in rows:
        for i, c in enumerate(row):
            w[i] = max(w[i], len(str(c)))
    def bar(l, m, r):
        return l + m.join("─" * (w[i] + 2) for i in range(cols)) + r
    def fmt(cells, center=False):
        out = []
        for i, c in enumerate(cells):
            c = str(c)
            if center:
                out.append(" " + c.center(w[i]) + " ")
            elif i <= 2:          # case, start state, op -> left
                out.append(" " + c.ljust(w[i]) + " ")
            else:                 # numeric columns -> right
                out.append(" " + c.rjust(w[i]) + " ")
        return "│" + "│".join(out) + "│"
    lines = [bar("┌", "┬", "┐"), fmt(headers, center=True), bar("├", "┼", "┤")]
    for j, row in enumerate(rows):
        lines.append(fmt(row))
        lines.append(bar("├", "┼", "┤") if j < len(rows) - 1 else bar("└", "┴", "┘"))
    return "\n".join(lines)

def latency_summary(case_rows, args):
    homes = sorted({r["home"] for r in case_rows}); sns = sorted({r["start_node"] for r in case_rows})
    ons = sorted({r["op_node"] for r in case_rows})
    H = homes[0] if len(homes)==1 else "mixed"; SN = sns[0] if len(sns)==1 else "mixed"
    ON = ons[0] if len(ons)==1 else "mixed"
    dev_acc = (f"; dev_access={args.dev_access} dev_gap={args.dev_gap}"
               if (args.dev_access != "scan" or args.dev_gap != 0) else "")
    cap = (f"Latency (median; {args.sweep_mode} mode; line home={H}, seeded on {SN}, "
           f"operated from {ON}; tests={args.tests} dev_tests={args.dev_tests} iters={args.iters}; "
           f"prefetch={args.prefetch}; dev_rd_hints={args.dev_rd_hints} dev_wr_hints={args.dev_wr_hints}"
           f"{dev_acc})")
    headers = ["case", "start state", "op", "median ns", "p99 ns", "min ns"]
    rows = []
    for r in case_rows:
        rows.append([r["case"], STATE_FULL.get(r["start_state"], r["start_state"]), r["op"],
                     str(round(float(r["median_ns"]))), str(round(float(r["p99_ns"]))), str(round(float(r["min_ns"])))])
    return cap + "\n\n" + _render_box(headers, rows)

def selftest():
    # host corners: no dev_hint suffix, dev_hint=None
    assert case_name("S0","S1","M","S0","R") == "S0.S1_M.S0_R"
    assert case_name("S1","S0","S/E","S1","W") == "S1.S0_SE.S1_W"
    assert parse_case("S0.S1_M.S0_R") == ("S0","S1","M","S0","R",None)
    assert parse_case("S1.S0_SE.S1_W") == ("S1","S0","S/E","S1","W",None)
    # honest S / E start states round-trip (host + device corners)
    assert case_name("S0","S0","S","S0","W") == "S0.S0_S.S0_W"
    assert case_name("S0","S0","E","S0","W") == "S0.S0_E.S0_W"
    assert parse_case("S0.S0_S.S0_W") == ("S0","S0","S","S0","W",None)
    assert parse_case("S0.S0_E.S0_W") == ("S0","S0","E","S0","W",None)
    # Sd (host sharer + device co-sharer) round-trips; host op, no hint
    assert case_name("HDM","S0","Sd","S1","R") == "HDM.S0_Sd.S1_R"
    assert parse_case("HDM.S0_Sd.S1_R") == ("HDM","S0","Sd","S1","R",None)
    assert looks_like_case("S1.S0_Sd.S1_R")
    assert parse_case(case_name("HDM","CXL","S","CXL","R","shared")) \
        == ("HDM","CXL","S","CXL","R","shared")
    assert looks_like_case("S0.S1_M.S0_R") and not looks_like_case("not-a-case")
    # start_node=CXL but op_node=host -> still a host op, no hint
    assert case_name("HDM","CXL","M","S0","R") == "HDM.CXL_M.S0_R"
    assert parse_case("HDM.CXL_M.S0_R") == ("HDM","CXL","M","S0","R",None)
    # device op corners (op_node=CXL): hint suffix, round-trips
    assert case_name("S0","S0","S/E","CXL","R","shared") == "S0.S0_SE.CXL_R-shared"
    assert case_name("S0","CXL","I","CXL","W","nc_push") == "S0.CXL_I.CXL_W-nc_push"
    assert parse_case("S0.S0_SE.CXL_R-shared") == ("S0","S0","S/E","CXL","R","shared")
    assert parse_case("S0.CXL_I.CXL_W-nc_push") == ("S0","CXL","I","CXL","W","nc_push")
    for h in ("nc","shared","owned"):
        assert parse_case(case_name("S1","S1","M","CXL","R",h)) == ("S1","S1","M","CXL","R",h)
    for h in ("nc","owned","nc_push"):
        assert parse_case(case_name("HDM","S0","I","CXL","W",h)) == ("HDM","S0","I","CXL","W",h)
    # legacy device names (no suffix, from pre-variant runs) -> old defaults
    assert parse_case("S0.S0_SE.CXL_R") == ("S0","S0","S/E","CXL","R","shared")
    assert parse_case("S0.S0_SE.CXL_W") == ("S0","S0","S/E","CXL","W","owned")
    assert looks_like_case("S0.S0_SE.CXL_W-nc_push")
    # matrix: device op_node fans out over hint lists; start_state=I collapses
    # to ONE start_node (snode-independent) -> 210 corners, not 270
    class A: pass
    a=A(); a.case=None; a.homes="S0,S1,HDM"; a.start_nodes="S0,S1,CXL"; a.op_nodes="S0,S1,CXL"
    a.start_states="I,S/E,M"; a.ops="R,W"
    a.dev_rd_hints="nc,shared,owned"; a.dev_wr_hints="nc,owned,nc_push"
    cells = list(build_matrix(a))
    assert len(cells) == 210, len(cells)
    # host corners carry dev_hint=None; device corners carry a hint
    assert all((c[5] is None) == (c[3] != "CXL") for c in cells)
    assert {c[5] for c in cells if c[3]=="CXL" and c[4]=="R"} == {"nc","shared","owned"}
    assert {c[5] for c in cells if c[3]=="CXL" and c[4]=="W"} == {"nc","owned","nc_push"}
    assert sum(1 for c in cells if c[3] != "CXL") == 84    # host op corners
    assert sum(1 for c in cells if c[3] == "CXL") == 126   # device op corners (3 hints each)
    # I corners exist only under the first start_node
    assert {c[1] for c in cells if c[2] == "I"} == {"S0"}
    # the DEFAULT axis ships the honest S/E split (I,S,E,M) -> 300 cells
    assert START_STATES == ("I","S","E","M"), START_STATES
    a.start_states=",".join(START_STATES)
    assert len(list(build_matrix(a))) == 300, len(list(build_matrix(a)))
    a.tests=512; a.dev_tests=16
    assert eff_tests(a,"CXL")==16 and eff_tests(a,"S0")==512 and eff_tests(a,"S1")==512
    # random-access passthrough: device-access flags are emitted ONLY when non-default,
    # so a default sweep is byte-identical and works against the pre-random-mode C binary.
    class B: pass
    b=B(); b.dev_access="scan";   b.dev_gap=0;   assert dev_access_args(b) == []
    b.dev_access="random"; b.dev_gap=0;   assert dev_access_args(b) == ["--dev-access","random"]
    b.dev_access="scan";   b.dev_gap=512; assert dev_access_args(b) == ["--dev-gap","512"]
    b.dev_access="random"; b.dev_gap=512; assert dev_access_args(b) == ["--dev-access","random","--dev-gap","512"]
    # 51 -> 67 on 2026-09-03: PASS_N/O (device PRQ residency + its reject
    # counters) and PASS_P/Q/R (breakdown_tor_residency) add 16 figures.
    assert len(PMON_FIGS) == 67 and len(PMON_FIG_COLS) == 201
    d = parse_pmon("PMON case=S0.S1_M.S0_R pmon_reps=5 replay_samples=4096 snoop_resp_lnd=12.5 "
                   "snoop_resp_lnd_s0=11.0 snoop_resp_lnd_s1=1.5 "
                   "snoops_sent_all=20.0 top_socket=0 top_cha=7 top_cha_net=18.0")
    assert d["snoop_resp_lnd"]=="12.5" and d["top_cha"]=="7"
    assert d["snoop_resp_lnd_s0"]=="11.0" and d["snoop_resp_lnd_s1"]=="1.5"
    # new mean[min,max] emit: the bracketed token survives whitespace tokenization
    d = parse_pmon("PMON case=X pmon_reps=5 replay_samples=4096 llc_s=6836.6[4305,10051] "
                   "llc_s_s0=6836.6[4305,10051] llc_s_s1=2012.6[109,5820] top_socket=0 top_cha=7 top_cha_net=18.0")
    assert d["llc_s"]=="6836.6[4305,10051]" and d["llc_s_s1"]=="2012.6[109,5820]"
    d = parse_clst("CLST case=HDM.CXL_M.S0_R h2d=12 control=40 td0=12 td1=0 th0=0 th1=0")
    assert d["h2d"]=="12" and d["control"]=="40"
    assert abs(pct([1,2,3,4,5],0.95)-4.8) < 1e-9
    # reconstruction fallbacks (resume when run.log/markers were deleted)
    rpt = ("tests=512 iters=64 seed=0 pmon_reps=5 pmon_raw=0 sweep=scan\n"
           "timed: samples=32768 median_ns=210.0\n"
           "  snoops_sent_all            350.8[173,610]          129.2[38,256]          480.0[319,866]\n"
           "  dir_lookup_snp             409.2[114,1310]         99.8[1,421]            509.0[162,1311]\n"
           "  home CHA (snoops_sent_all spike): S0 CHA28 = 46.0[28,64]\n"
           "==== CLST H2D snoop capture (filter PA=0x1abade000 4096 B) ====\n"
           "  positive control = 4 beats [instrument PASS]\n"
           "  MEASUREMENT h2d = 0 beats over 64 measured ops\n"
           "  per-channel: td0=0 td1=0 th0=0 th1=4\nDONE\n")
    p = pmon_from_rpt(rpt)
    assert p["snoops_sent_all"]=="480.0[319,866]" and p["dir_lookup_snp"]=="509.0[162,1311]", p
    assert p["snoops_sent_all_s0"]=="350.8[173,610]" and p["snoops_sent_all_s1"]=="129.2[38,256]", p  # per-socket split, mean[min,max]
    assert p["top_socket"]=="0" and p["top_cha"]=="28" and p["pmon_reps"]=="5", p
    assert p["replay_samples"]=="32768" and p["snoops_sent_bcst_local"]=="0", p  # missing fig -> 0
    c = clst_from_rpt(rpt)
    assert c["h2d"]=="0" and c["control"]=="4" and c["th1"]=="4", c
    assert last_nonempty_line.__name__ == "last_nonempty_line"
    print(f"selftest OK (210 cells, hint variants, dev-access passthrough, {len(PMON_FIGS)} figures, "
          "mean[min,max] emit/reconstruct, CLST parse, naming, percentiles)")

class _Tee:
    def __init__(self, *streams): self.streams = streams
    def write(self, s):
        for st in self.streams: st.write(s); st.flush()
    def flush(self):
        for st in self.streams: st.flush()

_GOV_PATH  = "/sys/devices/system/cpu/cpu{n}/cpufreq/scaling_governor"
_MINF_PATH = "/sys/devices/system/cpu/cpu{n}/cpufreq/scaling_min_freq"
_MAXF_PATH = "/sys/devices/system/cpu/cpu{n}/cpufreq/scaling_max_freq"

def pin_governors(cpus, gov="performance"):
    """Pin the cpufreq governor AND the frequency floor on the timing CPUs
    for the run; return {cpu: (prev_governor, prev_min_freq)} so the caller
    can restore them. The TSC timing bracket is core-clock-bound (~89
    cycles), so a load-following clock moves the per-sample floor (113 ns @
    0.8 GHz, 44 ns @ 2.0 GHz base, 22 ns @ turbo). The performance governor
    alone only raises the *allowed* P-state — the actual clock still tracks
    load, which split one run's floors between corners with and without
    device-driving construction work (issue doc §10). Raising
    scaling_min_freq to scaling_max_freq removes the downclock headroom so
    every corner (and latency_refs) measures at the same turbo floor.
    Best-effort: a missing cpufreq tree (VM, ACPI off) must never fail the
    sweep."""
    prev = {}
    for n in sorted(set(cpus)):
        gov_p, min_p, max_p = (q.format(n=n) for q in (_GOV_PATH, _MINF_PATH, _MAXF_PATH))
        try:
            with open(gov_p) as f: cur_gov = f.read().strip()
            if cur_gov != gov:
                with open(gov_p, "w") as f: f.write(gov)
            cur_min = max_f = None
            try:
                with open(min_p) as f: cur_min = f.read().strip()
                with open(max_p) as f: max_f = f.read().strip()
                if cur_min != max_f:
                    with open(min_p, "w") as f: f.write(max_f)
            except OSError as e:
                print(f"WARN: cannot pin min_freq on cpu{n}: {e} (floor may drift with load)")
            prev[n] = (cur_gov, cur_min)
            print(f"cpufreq: cpu{n} governor {cur_gov} -> {gov}"
                  + (f", min_freq {cur_min} -> {max_f}" if max_f else ""))
        except OSError as e:
            print(f"WARN: cannot pin governor on cpu{n}: {e} (timing floor may drift)")
    return prev

def warm_cpus(cpus, seconds=5):
    """Busy-spin each timing CPU so it actually reaches the turbo P-state
    before anything is measured. Pinning scaling_min_freq=max alone is not
    enough: the PCU grants the turbo range only after ~2.5 s of sustained
    load on this part (measured: cur_freq sits at 2.0 GHz through 2.0 s of
    spin, jumps to 4.0 GHz at 2.5 s), so the first measured work after the
    pin (latency_refs and the first corner) would otherwise read a
    base-clock bracket floor (45 ns) while every later corner reads the
    turbo floor (22 ns). The pin's real job is to stop the clock falling
    back DOWN between corners; this spin does the initial ramp.
    Best-effort."""
    procs = []
    for n in sorted(set(cpus)):
        try:
            procs.append(subprocess.Popen(
                ["taskset", "-c", str(n), "timeout", str(seconds),
                 "sh", "-c", "while :; do :; done"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        except OSError as e:
            print(f"WARN: cannot warm cpu{n}: {e} (first corner floor may read cold)")
    if procs:
        print(f"cpufreq: warming {len(procs)} timing CPU(s) {seconds}s to ramp turbo ...",
              flush=True)
        for p in procs: p.wait()

def restore_governors(prev):
    for n, (gov, min_f) in prev.items():
        try:
            if min_f is not None:
                with open(_MINF_PATH.format(n=n), "w") as f: f.write(min_f)
            with open(_GOV_PATH.format(n=n), "w") as f: f.write(gov)
            print(f"cpufreq: cpu{n} governor restored -> {gov}"
                  + (f", min_freq restored -> {min_f}" if min_f is not None else ""))
        except OSError as e:
            print(f"WARN: cannot restore governor on cpu{n}: {e}")

_UNCORE_MSR = 0x620   # UNCORE_RATIO_LIMIT: [6:0] max ratio, [14:8] min ratio (100 MHz units)

def pin_uncore(cpus):
    """Pin the uncore ratio min=max (MSR 0x620) on each socket touched by the
    timing CPUs; return {cpu: saved_value} for restore_uncore(). The CHA/mesh
    clock follows uncore frequency, and it drifts with load (1.7 -> 0.8 GHz
    observed between PMON passes), which moves every LLC-and-beyond latency
    leg; TOR-residency differencing against this run is only valid if the
    uncore held one frequency (latency_breakdown.md P0). Same recipe as
    bridge_mesh/percore_latency_probe.py. Best-effort: a missing msr-tools or
    /dev/cpu/*/msr must never fail the sweep."""
    saved = {}
    for n in sorted(set(cpus)):
        try:
            val = int(subprocess.run(["rdmsr", "-p", str(n), hex(_UNCORE_MSR)],
                                     check=True, capture_output=True,
                                     text=True).stdout.strip(), 16)
            maxr = val & 0x7F
            subprocess.run(["wrmsr", "-p", str(n), hex(_UNCORE_MSR),
                            hex((val & ~0x7F00) | (maxr << 8))], check=True)
            saved[n] = val
            print(f"uncore: cpu{n} 0x620 {val:#x} -> min=max ratio {maxr} ({maxr*100} MHz)")
        except (OSError, ValueError, subprocess.SubprocessError) as e:
            print(f"WARN: cannot pin uncore via cpu{n}: {e} "
                  f"(uncore may drift; residency differencing against this run is unsafe)")
    return saved

def restore_uncore(saved):
    for n, val in saved.items():
        try:
            subprocess.run(["wrmsr", "-p", str(n), hex(_UNCORE_MSR), hex(val)], check=True)
            print(f"uncore: cpu{n} 0x620 restored -> {val:#x}")
        except (OSError, subprocess.SubprocessError) as e:
            print(f"WARN: cannot restore uncore via cpu{n}: {e}")

def measure_references(args, run_dir):
    """Measure the platform reference latencies (bin/latency_refs) into
    <run_dir>/references.csv; the bar plotter draws them as dashed lines.
    Re-measured on every fresh/resume/rerun pass so the references reflect the
    machine conditions of THIS run. Best-effort: a missing binary or a failed
    measurement must never fail the sweep."""
    binp = os.path.join(args.bin_dir, "latency_refs")
    outp = os.path.join(run_dir, "references.csv")
    cmd = [binp, "--cpu", str(args.cpu_s0), "--out", outp]
    if args.hdm_node >= 0:
        cmd += ["--hdm-node", str(args.hdm_node)]
    try:
        print("measuring platform reference latencies ...", flush=True)
        subprocess.run(cmd, timeout=300, check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        print(f"  references -> {outp}", flush=True)
    except (OSError, subprocess.SubprocessError) as e:
        print(f"  WARN: reference measurement failed ({e}); "
              f"plots will have no reference lines", flush=True)

def main():
    args = parse_args()
    if args.selftest: selftest(); return
    if args.rerun and args.resume:
        print("ERROR: use either --resume or --rerun, not both", file=sys.__stderr__); sys.exit(2)
    rerunning = bool(args.rerun)
    resuming  = bool(args.resume)
    if rerunning and not args.case:
        print("ERROR: --rerun requires --case <corner>[,<corner>,...] naming the corner(s) "
              "to re-measure", file=sys.__stderr__); sys.exit(2)
    if rerunning or resuming:
        run_dir = (args.rerun or args.resume).rstrip("/")
        if not os.path.isdir(run_dir):
            print(f"ERROR: run dir not found: {run_dir}", file=sys.__stderr__); sys.exit(2)
        ts = os.path.basename(run_dir); rec = recover_params(run_dir, args); logmode = "a"
    else:
        ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        run_dir = os.path.join(args.out_dir, f"cacheline_state_lat_{ts}")
        pathlib.Path(run_dir).mkdir(parents=True, exist_ok=True); logmode = "w"
    sweep_log = open(os.path.join(run_dir, "sweep.log"), logmode)
    sys.stdout = _Tee(sys.__stdout__, sweep_log)
    sys.stderr = _Tee(sys.__stderr__, sweep_log)
    if rerunning or resuming:
        print(f"== {'RERUN' if rerunning else 'RESUME'} {run_dir} ==")
        if rerunning:
            print(f"rerun corners: {sorted({case_name(*c) for c in build_matrix(args)})}")
        dev_acc = (f"dev_access={args.dev_access} dev_gap={args.dev_gap} "
                   if (args.dev_access != "scan" or args.dev_gap != 0) else "")
        print(f"recovered params: tests={args.tests} dev_tests={args.dev_tests} iters={args.iters} "
              f"seed={args.seed} pmon_reps={args.pmon_reps} pmon_raw={args.pmon_raw} "
              f"sweep_mode={args.sweep_mode} prefetch={args.prefetch} {dev_acc}"
              f"rd_hint={args.dev_rd_hint} wr_hint={args.dev_wr_hint}  "
              f"(device cells op_node=CXL use dev_tests={args.dev_tests})"
              + ("" if rec else "  (WARNING: no prior result.rpt; using CLI defaults)"), flush=True)
    if rerunning:
        rerun_cells = list(build_matrix(args))                 # the --case corner(s) to re-measure
        rerun_set = {case_name(*c) for c in rerun_cells}
        cells = existing_cases_ordered(run_dir)                # every corner already in the run
        have = {case_name(*c) for c in cells}
        cells += [c for c in rerun_cells if case_name(*c) not in have]  # plus brand-new corner(s)
    else:
        cells = list(build_matrix(args)); rerun_set = None
    case_rows=[]; pmon_rows=[]; clst_rows=[]; failed=[]; skipped=0; consec_hang=0
    enable_bar(args.bdf)   # device/HDM + host-S corners need the BAR; arm it up front
    prev_governors = pin_governors((args.cpu_s0, args.cpu_s1))
    prev_uncore = pin_uncore((args.cpu_s0, args.cpu_s1))
    warm_cpus((args.cpu_s0, args.cpu_s1))
    measure_references(args, run_dir)
    try:
        with open(os.path.join(run_dir, "sweep.rpt"), logmode) as rpt:
            dev_acc = (f" dev_access={args.dev_access} dev_gap={args.dev_gap}"
                       if (args.dev_access != "scan" or args.dev_gap != 0) else "")
            rpt.write(f"cacheline_state_lat sweep {ts}"
                      f"{' RERUN' if rerunning else ' RESUME' if resuming else ''}\n"
                      f"cases={len(cells)} tests={args.tests} dev_tests={args.dev_tests} iters={args.iters} "
                      f"pmon_reps={args.pmon_reps} pmon_raw={args.pmon_raw} sweep_mode={args.sweep_mode} "
                      f"prefetch={args.prefetch}{dev_acc}\n")
            for i, cell in enumerate(cells, 1):
                home, sn, ss, on, op, dh = cell
                cn = case_name(home, sn, ss, on, op, dh)
                case_dir = corner_dir(run_dir, cn)
                if rerunning:
                    do_run = cn in rerun_set            # rerun ONLY the named corner(s)
                else:
                    do_run = args.force_rerun or not case_is_done(case_dir)
                if not do_run:
                    pm, cl, src = load_done_case(case_dir); rc = 0; skipped += 1
                    t_used, i_used = done_tests_iters(case_dir, eff_tests(args, on), args.iters)
                    print(f"[{i}/{len(cells)}] {cn} ... "
                          f"{'kept' if rerunning else 'done, skipped'} (src={src})", flush=True)
                else:
                    # rerun reuses the corner's recorded tests/iters unless overridden on the CLI,
                    # so a partial update is a faithful re-measurement by default.
                    if rerunning:
                        t_orig, i_orig = done_tests_iters(case_dir, eff_tests(args, on), args.iters)
                        t_run = eff_tests(args, on) if _cli_flag(("--tests", "--dev-tests")) else t_orig
                        i_run = args.iters          if _cli_flag(("--iters",))             else i_orig
                    else:
                        t_run, i_run = None, None
                    print(f"[{i}/{len(cells)}] {cn} ...{' RERUN' if rerunning else ''}", flush=True)
                    rc, out, case_dir = run_case(args, cell, run_dir, tests=t_run, iters=i_run)
                    # device corners (op_node=CXL) can wedge the IP (esp. WR_NC_PUSH/ItoMWr).
                    # On a timeout, run the --reset-only recovery ladder and retry once;
                    # abort if too many hang back-to-back (the IP is deeply wedged).
                    if on == "CXL" and rc == -1:
                        consec_hang += 1
                        print(f"    HANG (timeout) on device corner "
                              f"(consecutive {consec_hang}/{args.max_consecutive_hang})", flush=True)
                        if consec_hang >= args.max_consecutive_hang:
                            failed.append(cn); rpt.write(f"FAIL rc={rc} {cn}\n")
                            rpt.write(f"ABORT: {consec_hang} consecutive device hangs at {cn}\n")
                            print(f"  ABORT: {consec_hang} consecutive device hangs; IP wedged. "
                                  f"Recover with `sudo {args.bin_dir}/tgen_test {args.bdf} --reset-only` "
                                  f"then --resume {run_dir}", flush=True)
                            break
                        reset_tgen(args)
                        print(f"    retrying {cn} after reset", flush=True)
                        rc, out, case_dir = run_case(args, cell, run_dir, tests=t_run, iters=i_run)
                    if on == "CXL" and rc == 0:
                        consec_hang = 0      # a clean device corner clears the streak
                    pm = parse_pmon(out); cl = parse_clst(out)
                    t_used = t_run if t_run is not None else eff_tests(args, on)
                    i_used = i_run if i_run is not None else args.iters
                dev_hint = dh or "-"
                st = case_stats(case_dir)
                case_rows.append(dict(case=cn, home=home, start_node=sn, start_state=ss, op_node=on, op=op,
                                      dev_hint=dev_hint, tests=t_used, iters=i_used, rc=rc,
                                      timing_source=("fpga" if on=="CXL" else "tsc"), **st))
                row = dict(case=cn, home=home, start_node=sn, start_state=ss, op_node=on, op=op,
                           dev_hint=dev_hint,
                           pmon_reps=pm.get("pmon_reps","0"), replay_samples=pm.get("replay_samples","0"),
                           rc=rc, top_socket=pm.get("top_socket","-1"), top_cha=pm.get("top_cha","-1"),
                           top_cha_net=pm.get("top_cha_net","0"))
                for k in PMON_FIG_COLS: row[k] = pm.get(k, "0")
                pmon_rows.append(row)
                clst_rows.append(dict(case=cn, home=home, start_node=sn, start_state=ss, op_node=on, op=op,
                                      dev_hint=dev_hint, rc=rc,
                                      **{k: cl.get(k,"0") for k in ("h2d","control","td0","td1","th0","th1")}))
                if rc != 0: failed.append(cn); rpt.write(f"FAIL rc={rc} {cn}\n")
            write_case_summary(os.path.join(run_dir,"case_summary.csv"), case_rows)
            write_pmon_summary(os.path.join(run_dir,"pmon_summary.csv"), pmon_rows)
            write_clst_summary(os.path.join(run_dir,"clst_summary.csv"), clst_rows)
            if rerunning:  # keep the caption's tests/dev_tests faithful to the merged set
                ht = [int(r["tests"]) for r in case_rows if r["timing_source"] == "tsc"]
                dt = [int(r["tests"]) for r in case_rows if r["timing_source"] == "fpga"]
                if ht: args.tests = max(ht, key=ht.count)
                if dt: args.dev_tests = max(dt, key=dt.count)
            summ = latency_summary(case_rows, args)
            with open(os.path.join(run_dir, "latency_summary.txt"), "w") as sf:
                sf.write(summ + "\n")
            print("\n" + summ + "\n")
            rpt.write(f"skipped(done)={skipped} ran={len(cells)-skipped} "
                      f"failed={len(failed)}: {','.join(failed) if failed else '-'}\n")
        # render latency PDF + bar charts from the freshly written per-case CSVs.
        # All measurement data + summaries are already on disk above; rendering is a
        # pure post-process. run_plots() already runs each plotter as an isolated
        # subprocess and swallows their failures, but we also guard the call itself so
        # an unexpected exception in the plot driver can never fail the sweep.
        try:
            run_plots(run_dir)
        except Exception as e:
            print(f"WARN: plot rendering raised {e!r}; sweep data is intact, "
                  f"plots skipped", flush=True)
        # per-group PMON-per-op counter tables (<run_dir>/chart/). Pure stdlib,
        # reads the summaries written above; guarded so it can never fail the sweep.
        try:
            run_charts(run_dir)
        except Exception as e:
            print(f"WARN: chart rendering raised {e!r}; sweep data is intact, "
                  f"charts skipped", flush=True)
    finally:
        restore_governors(prev_governors)
        restore_uncore(prev_uncore)
        _chown_to_sudo_user(run_dir)
        print(f"done -> {run_dir}  "
              + (f"(reran {len(cells)-skipped}, kept {skipped})" if rerunning
                 else f"(skipped {skipped} already-done cases)"))

PLOT_SCRIPTS = ("plot_cacheline_state_pdf.py", "plot_cacheline_state_bar.py")

def run_plots(run_dir):
    """Render the latency PDF + bar charts for the run (writes <run_dir>/plots/).
    Best-effort: a missing script or absent numpy/matplotlib must never fail the
    sweep. When running as root under sudo, drive the plotters as the invoking
    user (-H -u) so they pick up that user's site-packages -- matplotlib here is
    a `pip3 install --user` install, not visible to root."""
    here = os.path.dirname(os.path.abspath(__file__))
    sudo_user = os.environ.get("SUDO_USER")
    # The sweep wrote run_dir as root, but the plotters run dropped to sudo_user (for
    # their --user matplotlib) and must create run_dir/plots -- a root-owned dir they
    # cannot write. Hand the tree to that user FIRST; the finally-chown is then just a
    # redundant safety net. (Was the cause of "PermissionError: .../plots".)
    if sudo_user and os.geteuid() == 0:
        _chown_to_sudo_user(run_dir)
    print("rendering plots ...", flush=True)
    for name in PLOT_SCRIPTS:
        script = os.path.join(here, name)
        if not os.path.isfile(script):
            print(f"  WARN: plot script not found: {script}", flush=True); continue
        cmd = [sys.executable, script, run_dir]
        if sudo_user and os.geteuid() == 0:
            cmd = ["sudo", "-H", "-u", sudo_user] + cmd
        try:
            r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        except Exception as e:
            print(f"  WARN: could not launch {name}: {e}", flush=True); continue
        if r.returncode == 0:
            tail = [l for l in r.stdout.splitlines() if "written to" in l]
            print(f"  {name}: {tail[-1] if tail else 'ok'}", flush=True)
        else:
            print(f"  WARN: {name} rc={r.returncode} (is numpy/matplotlib installed "
                  f"for {sudo_user or 'this user'}?)", flush=True)
            for l in r.stdout.strip().splitlines()[-4:]:
                print("    " + l, flush=True)

def run_charts(run_dir):
    """Render the per-group PMON-per-op text tables (writes <run_dir>/chart/).
    Pure stdlib; best-effort — a missing script or short CSV must never fail the
    sweep. Reads case_summary.csv + pmon_summary.csv (already on disk). Runs as
    the current user; the finally-chown fixes ownership of any root-written files."""
    here = os.path.dirname(os.path.abspath(__file__))
    script = os.path.join(here, "chart_cacheline_state.py")
    if not os.path.isfile(script):
        print(f"  WARN: chart script not found: {script}", flush=True); return
    try:
        r = subprocess.run([sys.executable, script, run_dir],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    except Exception as e:
        print(f"  WARN: could not launch chart_cacheline_state.py: {e}", flush=True); return
    if r.returncode == 0:
        tail = [l for l in r.stdout.splitlines() if "tables written" in l]
        print(f"  chart_cacheline_state.py: {tail[-1] if tail else 'ok'}", flush=True)
    else:
        print(f"  WARN: chart_cacheline_state.py rc={r.returncode}", flush=True)
        for l in r.stdout.strip().splitlines()[-4:]:
            print("    " + l, flush=True)

def _chown_to_sudo_user(path):
    uid=os.environ.get("SUDO_UID"); gid=os.environ.get("SUDO_GID")
    if uid and gid:
        for root,dirs,files in os.walk(path):
            for n in dirs+files:
                try: os.chown(os.path.join(root,n),int(uid),int(gid))
                except OSError: pass
        try: os.chown(path,int(uid),int(gid))
        except OSError: pass

if __name__ == "__main__":
    main()
