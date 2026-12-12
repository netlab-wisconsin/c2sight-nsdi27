#!/usr/bin/env python3
"""Plan A / B / D driver — iMC + M2M (+ CHA for D) perf around bin/sf_dir_fingerprint.

RUN ON A QUIET MACHINE. The perf uncore counters (iMC/M2M/CHA) count ALL traffic
on the socket; a busy box swamps the ~1/line signal.

Plans (pick with --plan):
  A  is the device EXTERNAL for the S1 in-memory directory? (iMC CAS_WR fingerprint)
  B  does the REMOTE device-held read do an EXTRA DRAM read? (+36 ns t_devX)
     --holder S|E|M picks the device state: S=RdShared, E=RdOwn, M=write-seed.
  D  reconcile remote-only CAS_WR with CHA DIR_UPDATE on the plan-B windows.

Output: log/plan_<tag>_<ts>/ with summary.csv + a printed verdict table.

Usage:
  sudo python3 python/experiments/latency_breakdown/plan_ab_probe.py --plan A
  sudo python3 python/experiments/latency_breakdown/plan_ab_probe.py --plan B --holder S    # or E / M
  sudo python3 python/experiments/latency_breakdown/plan_ab_probe.py --plan D --holder S
Self-test (no hardware):
  python3 python/experiments/latency_breakdown/plan_ab_probe.py --self-test
"""
import argparse, datetime, glob, pathlib, re, signal, subprocess, sys, time, statistics

N_IMC, N_M2M = 8, 4
# free-running iMC PMUs expose dclk (DRAM clock) WITHOUT using a general counter
# slot; plan E uses it to convert RPQ occupancy cycles -> ns. (count/window = Hz)
N_DCLK = len(glob.glob("/sys/bus/event_source/devices/uncore_imc_free_running_*")) or 4


def cha_boxes():
    """All uncore_cha_<n> PMU instances the kernel exposes."""
    out = []
    for p in glob.glob("/sys/devices/uncore_cha_*"):
        try:
            out.append(int(p.rsplit("_", 1)[1]))
        except ValueError:
            pass
    return sorted(out)


def build_events(plan):
    """perf -e string. Each PMU instance gets <=4 events so there is no
    multiplexing: iMC 2/box, M2M 3/box, and for plan D each CHA box 2/box
    (DIR_UPDATE HA + TOR). SPR has >=4 programmable counters per iMC/M2M/CHA
    box, so these fit without time-multiplexing."""
    ev = []
    for i in range(N_IMC):
        ev += [f"uncore_imc_{i}/event=0x05,umask=0xcf/",   # CAS_COUNT.RD
               f"uncore_imc_{i}/event=0x05,umask=0xf0/"]    # CAS_COUNT.WR
    for i in range(N_M2M):
        ev += [f"uncore_m2m_{i}/event=0x20,umask=0x01/",    # DIRECTORY_LOOKUP.ANY
               f"uncore_m2m_{i}/event=0x56,umask=0x0f/",    # PREFCAM_INSERTS
               f"uncore_m2m_{i}/event=0x58,umask=0x0f/"]    # PREFCAM_DEMAND_DROPS
    if plan == "D":
        for c in cha_boxes():
            ev += [f"uncore_cha_{c}/event=0x21,umask=0x01/",  # DIR_UPDATE.HA
                   f"uncore_cha_{c}/event=0x21,umask=0x02/"]  # DIR_UPDATE.TOR
    return ",".join(ev)


# label -> unique substring to match in a perf -x, line
LABELS_BASE = [("imc_rd", "umask=0xcf"), ("imc_wr", "umask=0xf0"),
               ("m2m_dirlk", "event=0x20,"), ("m2m_prefins", "event=0x56,"),
               ("m2m_prefdrop", "event=0x58,")]
LABELS_CHA = [("cha_dirup_ha", "event=0x21,umask=0x01"),
              ("cha_dirup_tor", "event=0x21,umask=0x02")]


def build_labels(plan):
    return LABELS_BASE + (LABELS_CHA if plan == "D" else [])


# plan E (t_devX Test E, doc §7.6): iMC RPQ residency + M2M routing, split into
# TWO perf groups so no iMC/M2M box ever runs >4 general events -> perf does NOT
# time-multiplex (a ~1/line signal cannot survive multiplexing). dclk rides the
# free-running PMU (no general slot). Labels match a unique substring of the
# perf -x, event field (full event=..,umask=.. where two events share a code).
LABELS_E1 = [("rpq_occ0", "event=0x80"), ("rpq_occ1", "event=0x81"),
             ("rpq_ins", "event=0x10"),  ("imc_rd", "umask=0xcf"),
             ("m2m_prefins", "event=0x56"), ("m2m_prefdrop", "event=0x58"),
             ("m2m_imcrd_all", "umask=0x304"), ("m2m_imcrd_ddr", "umask=0x308")]
LABELS_E2 = [("act_rd", "event=0x02"), ("pre_rd", "event=0x03"),
             ("rpq_ne", "event=0x11"),  ("imc_rd", "umask=0xcf"),
             ("m2m_byp_take", "event=0x15,umask=0x01"),
             ("m2m_byp_notk", "event=0x15,umask=0x02")]
# E3: M2M return-path discriminators. d2upi_nt_dir = cycles the fast Direct2UPI
# return was blocked by DIRECTORY STATE (the clean-vs-dirty smoking gun: a clean
# device-S line on the home socket may force the remote return off the fast path).
# d2c_nt_dir = the local-return (Direct2Core) analog. dir_lk_s = data returns to
# egress found in S directory state (sanity: our device-S lines). All perf-
# expressible (umask only, no xtra >bit55). Lowercase hex to match perf echo.
LABELS_E3 = [("imc_rd", "umask=0xcf"),
             ("d2upi_nt_dir", "event=0x1a,umask=0x01"),
             ("d2upi_nt_crd", "event=0x1b,umask=0x01"),
             ("d2c_nt_dir",   "event=0x17,umask=0x01"),
             ("dir_lk_s",     "event=0x20,umask=0x04")]


def _imc(spec): return [f"uncore_imc_{i}/{spec}/" for i in range(N_IMC)]
def _m2m(spec): return [f"uncore_m2m_{i}/{spec}/" for i in range(N_M2M)]


def event_groups(plan):
    """[(group_name, perf_event_string, labels)]. A/B/D = one group (unchanged).
    E = three multiplex-free groups: each iMC box runs <=4 general events
    (E1: RPQ_OCC PCH0/1 + RPQ_INSERTS + CAS_RD; E2: ACT + PRE + RPQ_NE + CAS_RD;
    E3: CAS_RD anchor only), each M2M box <=4 (E1: PREFCAM x2 + IMC_READS x2;
    E2: BYPASS x2; E3: D2UPI_NT_DIR + D2UPI_NT_CRD + D2C_NT_DIR + DIR_LOOKUP.S).
    E3 is the 'is t_devX in the M2M return path' probe. dclk is NOT in-band (it
    splits under --per-socket); measure_dclk_ghz() reads it once."""
    if plan != "E":
        return [("all", build_events(plan), build_labels(plan))]
    e1 = (_imc("event=0x80") + _imc("event=0x81") + _imc("event=0x10,umask=0x03")
          + _imc("event=0x05,umask=0xcf")
          + _m2m("event=0x56,umask=0x0f") + _m2m("event=0x58,umask=0x0f")
          + _m2m("event=0x24,umask=0x304") + _m2m("event=0x24,umask=0x308"))
    e2 = (_imc("event=0x02,umask=0x11") + _imc("event=0x03,umask=0x11")
          + _imc("event=0x11,umask=0x03") + _imc("event=0x05,umask=0xcf")
          + _m2m("event=0x15,umask=0x01") + _m2m("event=0x15,umask=0x02"))
    e3 = (_imc("event=0x05,umask=0xcf")
          + _m2m("event=0x1a,umask=0x01") + _m2m("event=0x1b,umask=0x01")
          + _m2m("event=0x17,umask=0x01") + _m2m("event=0x20,umask=0x04"))
    return [("E1", ",".join(e1), LABELS_E1), ("E2", ",".join(e2), LABELS_E2),
            ("E3", ",".join(e3), LABELS_E3)]


def rpq_ns_from(occ0, occ1, ins, dclk_ghz):
    """RPQ read-queue residency in ns (Little's law): mean queue depth summed
    over PCH0+PCH1 occupancy / inserts = cycles per read; / DCLK GHz = ns.
    occ/ins may be per-line (lines cancel in the ratio)."""
    if not ins or not dclk_ghz:
        return float("nan")
    return ((occ0 + occ1) / ins) / dclk_ghz


def plan_cases(args):
    s0, s1 = str(args.cpu_s0), str(args.cpu_s1)
    if args.plan == "A":
        return [
            ("idle",       ["--mode", "idle"]),
            ("devS_n1",    ["--mode", "devread",  "--hint", "shared", "--node", "1"]),
            ("devCurr_n1", ["--mode", "devread",  "--hint", "curr",   "--node", "1"]),
            ("s0read_n1",  ["--mode", "hostread", "--node", "1", "--pin-cpu", s0]),
            ("devS_n0",    ["--mode", "devread",  "--hint", "shared", "--node", "0"]),
        ], "S1", ["imc_wr", "m2m_dirlk", "imc_rd"]
    # plan B / D share the seed+read windows; --holder picks the device state.
    hint = {"S": "shared", "E": "own", "M": "m"}[args.holder]
    cases = [
        ("idle",        ["--mode", "idle"]),
        ("seedread_s0", ["--mode", "seedread", "--hint", hint, "--node", "1", "--pin-cpu", s0]),
        ("seedread_s1", ["--mode", "seedread", "--hint", hint, "--node", "1", "--pin-cpu", s1]),
        ("seedonly",    ["--mode", "devread",  "--hint", hint, "--node", "1"]),
        ("plain_s0",    ["--mode", "hostread", "--node", "1", "--pin-cpu", s0]),
    ]
    if args.plan == "D":
        return cases, "S1", ["imc_rd", "imc_wr", "cha_dirup_ha", "cha_dirup_tor", "m2m_dirlk"]
    if args.plan == "E":
        return cases, "S1", ["imc_rd", "rpq_ins", "m2m_prefins", "m2m_imcrd_all"]
    return cases, "S1", ["imc_rd", "m2m_prefins", "m2m_prefdrop", "m2m_dirlk"]


def enable_bar(bdf):
    try:
        subprocess.run(["setpci", "-s", bdf, "COMMAND=0x006"], check=False,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)
    except Exception as e:
        print(f"[warn] enable_bar: {e}")


def clear_uncore_freeze(cpus):
    """Clear the uncore-PMON global freeze MSR 0x2ff0 on one core per socket.
    cha_mon / cacheline_state_latency EXIT with it set, which makes perf read 0
    on every gated uncore counter (free-running dclk is immune). See memory
    project_uncore_pmon_freeze_gotcha."""
    for c in cpus:
        try:
            subprocess.run(["wrmsr", "-p", str(c), "0x2ff0", "0"], check=False,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
        except Exception as e:
            print(f"[warn] clear_uncore_freeze cpu{c}: {e}")


def measure_dclk_ghz():
    """DCLK (DRAM clock) is fixed; measure it once with an AGGREGATE read. Do NOT
    use --per-socket: it splits the single uncore_imc_free_running_0 instance
    across socket rows (~halves each), so a per-window read mis-reports the clock.
    Returns GHz (count over ~1 s) or nan."""
    try:
        p = subprocess.run(["perf", "stat", "-a", "-x,", "-e",
                            "uncore_imc_free_running_0/dclk/", "sleep", "1"],
                           capture_output=True, text=True, timeout=20)
        for line in (p.stderr + "\n" + p.stdout).splitlines():
            if "dclk" in line:
                try:
                    return float(line.split(",")[0]) / 1e9
                except (ValueError, IndexError):
                    pass
    except Exception as e:
        print(f"[warn] measure_dclk_ghz: {e}")
    return float("nan")


def parse_perf_text(text, labels):
    """-> ({socket:{label:count}}, window_s). Match label by substring; count is
    field[2]; socket is field[0] (S0/S1). Sums all matching PMU instances."""
    out, runtimes = {}, []
    for raw in text.splitlines():
        f = raw.split(",")
        if len(f) < 5 or not f[0].startswith("S"):
            continue
        lab = next((L for L, sub in labels if sub in raw), None)
        if lab is None:
            continue
        try:
            n = float(f[2])
        except ValueError:
            continue
        out.setdefault(f[0], {}).setdefault(lab, 0.0)
        out[f[0]][lab] += n
        m = re.search(r"/,(\d+),", raw)
        if m:
            runtimes.append(int(m.group(1)) / 1e9)
    win = sorted(runtimes)[len(runtimes) // 2] if runtimes else 0.0
    return out, win


def parse_perf(path, labels):
    return parse_perf_text(pathlib.Path(path).read_text(), labels)


def run_case(args, label, extra, run_dir, trial, events, labels):
    tag = f"{label}_t{trial}"
    perf_out = run_dir / f"perf_{tag}.csv"
    binp = str(pathlib.Path(args.bin_dir) / "sf_dir_fingerprint")
    cmd = [binp, args.bdf, "--pages", str(args.pages)] + extra
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, bufsize=1)
    ready = fired = None
    try:
        for line in proc.stdout:
            if line.startswith("READY"):
                ready = line.strip(); break
        if ready is None:
            raise RuntimeError(f"{tag}: binary exited before READY (BAR off? build?)")
        perf = subprocess.Popen(["perf", "stat", "-a", "--per-socket", "-x,",
                                 "-e", events, "-o", str(perf_out)])
        time.sleep(0.2)
        proc.stdin.write("\n"); proc.stdin.flush()
        for line in proc.stdout:
            if line.startswith("FIRED"):
                fired = line.strip(); break
        if fired is None:
            raise RuntimeError(f"{tag}: binary died during FIRE")
        time.sleep(0.2)
        perf.send_signal(signal.SIGINT); perf.wait(timeout=30)
        proc.stdin.write("\n"); proc.stdin.flush(); proc.wait(timeout=60)
    finally:
        if proc.poll() is None:
            proc.kill()
    counts, win = parse_perf(perf_out, labels)
    m = re.search(r"lines=(\d+)", fired or "")
    lines = int(m.group(1)) if m else 0
    return counts, win, lines


def self_test():
    class A:  # tiny argparse stand-in
        pass
    # plan_cases: holder maps to the right device hint
    for holder, hint in [("S", "shared"), ("E", "own"), ("M", "m")]:
        a = A(); a.plan = "B"; a.holder = holder; a.cpu_s0 = 0; a.cpu_s1 = 32
        cases, _, _ = plan_cases(a)
        sr0 = dict(cases)["seedread_s0"]
        assert sr0[sr0.index("--hint") + 1] == hint, (holder, sr0)
    # plan D advertises the CHA dir_update focus
    a = A(); a.plan = "D"; a.holder = "S"; a.cpu_s0 = 0; a.cpu_s1 = 32
    _, _, focus = plan_cases(a)
    assert "cha_dirup_ha" in focus and "cha_dirup_tor" in focus, focus
    # plan A case table + focus preserved by the rewrite
    a = A(); a.plan = "A"; a.holder = "S"; a.cpu_s0 = 0; a.cpu_s1 = 32
    cases_a, _, focus_a = plan_cases(a)
    assert [c for c, _ in cases_a] == ["idle", "devS_n1", "devCurr_n1", "s0read_n1", "devS_n0"], cases_a
    assert focus_a == ["imc_wr", "m2m_dirlk", "imc_rd"], focus_a
    # parse_perf_text classifies a CHA DIR_UPDATE line and sums per socket
    labels = build_labels("D")
    sample = (
        "S0,,1000,,uncore_imc_0/event=0x05,umask=0xcf/,2000000000,100.00,\n"
        "S1,,5.0,,uncore_cha_3/event=0x21,umask=0x01/,2000000000,100.00,\n"
        "S1,,7.0,,uncore_cha_9/event=0x21,umask=0x01/,2000000000,100.00,\n"
        "S1,,2.0,,uncore_cha_3/event=0x21,umask=0x02/,2000000000,100.00,\n"
    )
    counts, win = parse_perf_text(sample, labels)
    assert counts["S0"]["imc_rd"] == 1000.0, counts
    assert counts["S1"]["cha_dirup_ha"] == 12.0, counts   # 5 + 7 summed
    assert counts["S1"]["cha_dirup_tor"] == 2.0, counts
    assert abs(win - 2.0) < 1e-9, win
    # plan E: two multiplex-free groups; each iMC/M2M box runs <=4 general events
    groups_e = event_groups("E")
    assert [g[0] for g in groups_e] == ["E1", "E2", "E3"], groups_e

    def _maxbox(ev_str, pmu):
        from collections import Counter
        c = Counter()
        for tok in ev_str.split(","):
            m = re.match(rf"uncore_{pmu}_(\d+)/", tok)
            if m and "free_running" not in tok:
                c[m.group(1)] += 1
        return max(c.values()) if c else 0
    for gname, ev_str, _ in groups_e:
        assert _maxbox(ev_str, "imc") <= 4, (gname, ev_str)
        assert _maxbox(ev_str, "m2m") <= 4, (gname, ev_str)
    assert len(event_groups("B")) == 1, event_groups("B")     # A/B/D unchanged
    # RPQ ns math: (900+900)/100 cyc / 2.4 GHz = 7.5 ns ; guards on 0/None
    assert abs(rpq_ns_from(900, 900, 100, 2.4) - 7.5) < 1e-9
    assert rpq_ns_from(900, 900, 0, 2.4) != rpq_ns_from(900, 900, 0, 2.4)   # nan
    a = A(); a.plan = "E"; a.holder = "S"; a.cpu_s0 = 0; a.cpu_s1 = 32
    cases_e, fs_e, focus_e = plan_cases(a)
    assert dict(cases_e).get("seedread_s0") and fs_e == "S1", (cases_e, fs_e)
    assert "rpq_ins" in focus_e, focus_e
    print("self-test OK")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--plan", choices=["A", "B", "D", "E"],
                    help="A: dir fingerprint; B: extra DRAM read (t_devX); "
                         "D: CHA DIR_UPDATE reconcile; E: iMC RPQ / M2M split (t_devX tail)")
    ap.add_argument("--holder", choices=["S", "E", "M"], default="S")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--pages", type=int, default=2048)
    ap.add_argument("--trials", type=int, default=8)
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default="log")
    ap.add_argument("--cpu-s0", type=int, default=0)
    ap.add_argument("--cpu-s1", type=int, default=32)
    ap.add_argument("--dclk-ghz", type=float, default=0.0,
                    help="plan E: DRAM clock for RPQ ns conversion (0 = auto-measure)")
    args = ap.parse_args()
    if args.self_test:
        self_test(); return 0
    if not args.plan:
        ap.error("--plan is required (A|B|D|E) unless --self-test")

    cases, focus_sock, focus_ev = plan_cases(args)
    groups = event_groups(args.plan)
    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    tag = args.plan + (f"_{args.holder}" if args.plan in ("B", "D", "E") else "")
    run_dir = pathlib.Path(args.out_dir) / f"plan_{tag}_{ts}"
    run_dir.mkdir(parents=True, exist_ok=True)
    enable_bar(args.bdf)
    clear_uncore_freeze([args.cpu_s0, args.cpu_s1])
    if args.plan == "D" and not cha_boxes():
        print("[warn] no uncore_cha_* PMU found; plan D CHA dir_update columns will read nan")
    holder_str = f" holder={args.holder}" if args.plan in ("B", "D", "E") else ""
    print(f"[plan {args.plan}]{holder_str} {run_dir} pages={args.pages} "
          f"trials={args.trials} (focus: {focus_sock} {focus_ev})")
    dclk_val = args.dclk_ghz or (measure_dclk_ghz() if args.plan == "E" else 0.0)
    if args.plan == "E":
        print(f"[plan E] dclk = {dclk_val:.3f} GHz "
              f"({'override' if args.dclk_ghz else 'measured'})")

    rows = []
    for t in range(args.trials):
        for label, extra in cases:
            merged, last_lines, last_win = {}, 0, 0.0
            for gname, gevents, glabels in groups:
                counts, win, lines = run_case(args, label, extra, run_dir,
                                              f"{t}_{gname}", gevents, glabels)
                last_lines, last_win = lines, win
                for sock, d in counts.items():
                    for lab, cnt in d.items():
                        rows.append((label, t, sock, lab, cnt, win, lines))
                        merged.setdefault(sock, {})[lab] = cnt
            print(f"  {label:>12} t{t}: lines={last_lines:7d} win={last_win:5.2f}s "
                  f"{focus_sock} " + " ".join(
                  f"{e}={merged.get(focus_sock, {}).get(e, 0):.0f}" for e in focus_ev))

    csv = run_dir / "summary.csv"
    with csv.open("w") as fh:
        fh.write("case,trial,socket,label,count,window_s,lines\n")
        for r in rows:
            fh.write(",".join(str(x) for x in r) + "\n")

    def rate(sock, lab):
        v = [c / w for (cs, t, s, l, c, w, ln) in rows
             if cs == "idle" and s == sock and l == lab and w > 0]
        return statistics.median(v) if v else 0.0

    def perline(case, sock, lab):
        v = []
        for (cs, t, s, l, c, w, ln) in rows:
            if cs == case and s == sock and l == lab and ln > 0:
                v.append((c - rate(sock, lab) * w) / ln)
        return statistics.median(v) if v else float("nan")

    print(f"\n=== VERDICT (plan {args.plan}{holder_str}; net/line, "
          f"idle-subtracted, median; socket={focus_sock}) ===")
    hdr = f"{'case':<13}" + "".join(f"{e:>13}" for e in focus_ev)
    print(hdr); print("-" * len(hdr))
    for case, _ in cases:
        if case == "idle":
            continue
        print(f"{case:<13}" + "".join(f"{perline(case, focus_sock, e):>13.2f}" for e in focus_ev))
    if args.plan == "A":
        print("\nexpect: devS_n1 imc_wr ~1+ AND devCurr_n1 ~0 => device EXTERNAL for S1 dir.")
    elif args.plan == "B":
        s0 = perline("seedread_s0", focus_sock, "imc_rd")
        s1 = perline("seedread_s1", focus_sock, "imc_rd")
        print(f"\nkey: seedread_s0 - seedread_s1 (imc_rd) = {s0 - s1:+.2f} read/line "
              f"(+1 => remote does an extra DRAM read = t_devX; holder={args.holder}).")
    elif args.plan == "E":
        fs = focus_sock

        def rpq_cyc(case):
            ins = perline(case, fs, "rpq_ins")
            if not ins or ins != ins:
                return float("nan")
            return (perline(case, fs, "rpq_occ0") + perline(case, fs, "rpq_occ1")) / ins

        def rpq_ns(case):
            return rpq_ns_from(perline(case, fs, "rpq_occ0"), perline(case, fs, "rpq_occ1"),
                               perline(case, fs, "rpq_ins"), dclk_val)

        ecols = [("rpq_ins", lambda c: perline(c, fs, "rpq_ins")),
                 ("rpq_cyc", rpq_cyc), ("rpq_ns", rpq_ns),
                 ("imc_rd", lambda c: perline(c, fs, "imc_rd")),
                 ("prefins", lambda c: perline(c, fs, "m2m_prefins")),
                 ("m2m_imcrd", lambda c: perline(c, fs, "m2m_imcrd_all"))]
        print(f"\n--- plan E: iMC RPQ residency + M2M (socket {fs}, holder={args.holder}) ---")
        eh = f"{'case':<13}" + "".join(f"{n:>11}" for n, _ in ecols)
        print(eh); print("-" * len(eh))
        for case, _ in cases:
            if case == "idle":
                continue
            print(f"{case:<13}" + "".join(f"{fn(case):>11.2f}" for _, fn in ecols))
        s0n, s1n = rpq_ns("seedread_s0"), rpq_ns("seedread_s1")
        print(f"\nkey: rpq_ns remote-local = {s0n - s1n:+.1f} ns "
              f"(dclk~{dclk_val:.3f} GHz, holder={args.holder}).")
        print("     run BOTH --holder S and --holder M; t_devX RPQ tail = "
              "(S: s0-s1) - (M: s0-s1).")
        print("     M flat => exposed tail is iMC RPQ/DDR service; M2M imcrd/prefcam"
              " moves while rpq_ns flat => M2M egress/return.")
        # E3: M2M return-path discriminators (cycles/line, uncore ~2.3 GHz)
        UNCORE = 2.3
        rcols = [("d2upi_nt_dir", "d2upi_nt_dir"), ("d2upi_nt_crd", "d2upi_nt_crd"),
                 ("d2c_nt_dir", "d2c_nt_dir"), ("dir_lk_s", "dir_lk_s"),
                 ("imc_rd", "imc_rd")]
        print(f"\n--- plan E: M2M return-path (cyc/line; socket {fs}, holder={args.holder}) ---")
        rh = f"{'case':<13}" + "".join(f"{n:>14}" for n, _ in rcols)
        print(rh); print("-" * len(rh))
        for case, _ in cases:
            if case == "idle":
                continue
            print(f"{case:<13}" + "".join(
                f"{perline(case, fs, lab):>14.2f}" for _, lab in rcols))
        d0 = perline("seedread_s0", fs, "d2upi_nt_dir")
        d1 = perline("seedread_s1", fs, "d2upi_nt_dir")
        print(f"\nM2M key: d2upi_nt_dir s0(remote)={d0:.2f} s1(local)={d1:.2f} cyc/line "
              f"(~{(d0 - d1) / UNCORE:+.1f} ns remote-local).")
        print("     HIGH on clean-remote AND ~0 on M-remote (run --holder M) =>"
              " t_devX IS the dir-state-gated Direct2UPI return block in M2M.")
        print("     flat/zero on both => not the D2UPI block; M2M return not implicated.")
    else:  # D
        wr0 = perline("seedread_s0", focus_sock, "imc_wr")
        wr1 = perline("seedread_s1", focus_sock, "imc_wr")
        du = (perline("seedread_s0", focus_sock, "cha_dirup_ha")
              + perline("seedread_s0", focus_sock, "cha_dirup_tor"))
        print(f"\nkey: seedread_s0 - seedread_s1 (imc_wr) = {wr0 - wr1:+.2f} write/line ; "
              f"seedread_s0 CHA dir_update(ha+tor) = {du:+.2f}/line")
        print("     CAS_WR +1 with dir_update ~0 => memory-side side effect, NOT t_devX (§6.4);")
        print("     both +1 => sweep-chart CHA encoding/window needs a recheck.")
    print(f"\nwrote {csv}")
    print("REMINDER: run on a QUIET box; if idle rates are huge / neg controls != ~0, background swamped it.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
