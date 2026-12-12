#!/usr/bin/env python3
"""hc_spec_read.py -- H-C: does the home launch its speculative memory read
LATER for a device (PRQ) request than for a core (iA) request?

Design: doc/specs/2026-09-04-d2c-return-path-ds.zh.md; the hypothesis and its
ranking are doc/opened_issues/d2c_return_path/README.md §7.
Results go in that same README.

    sudo python3 hc_spec_read.py [--ops 3] [--reps 3] [--out-dir log/d2c_return_path]

WHY THIS TEST.  The device's memory-sourced read pays ~30 ns more than the
host's, measured against each requester's own cache-forward baseline, and the
home CHA's own TOR entry grows by the SAME amount for both -- so the extra time
is not the home doing more work.  One way to get that without any return-path
asymmetry: the home starts the DRAM read at a different POINT for the two
request classes.  A TOR residency cannot see this, because it measures how long
the entry lived, not when inside it the read was launched.

WHAT SEPARATES IT.  The M2M issues speculative memory reads through a prefetch
CAM.  `PREFCAM_INSERTS` counts them; `PREFCAM_DEMAND_DROPS` counts the ones a
demand request later subsumed.  If the home speculates for a core request and
not for a device request, PREFCAM_INSERTS per DRAM read differs between the two
corners.  That is a COUNT, so unlike a queue residency it does not need the two
corners to run at the same rate -- which they do not.

    H-C alive   : prefcam_ins/op   host >> device  (the host's read is launched
                  speculatively, the device's only on demand)
    H-C dead    : prefcam_ins/op   host ~= device  (both classes speculate, or
                  neither does)

The iMC read-pending-queue residency rides along as the CONTROL: once a read is
in the RPQ the DRAM does the same work for either requester, so a difference
there would mean the memory side is not symmetric and H-C is not the only thing
moving.  It is rate-sensitive (Little's law over an unmatched load), so it is
reported with each corner's achieved rate and is never quoted alone.

Two perf groups, because 8 iMC events do not fit on 4 counters per box:
  G1  iMC RPQ_OCC PCH0 + PCH1 + RPQ_INSERTS + CAS_COUNT.RD, and
      M2M PREFCAM_INSERTS + PREFCAM_DEMAND_DROPS + IMC_READS + DIRECT2CORE
  (one group is enough here; the two PMUs are separate, 4 events on each box).
stdlib only.
"""
import argparse, datetime, json, os, pathlib, statistics, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]

N_IMC, N_M2M = 8, 4

# label -> perf spec.  <=4 events per box on each PMU, so nothing multiplexes.
IMC_EVENTS = [
    ("rpq_occ0", "event=0x80"),            # RPQ_OCCUPANCY PCH0 (no umask)
    ("rpq_occ1", "event=0x81"),            # RPQ_OCCUPANCY PCH1
    ("rpq_ins",  "event=0x10,umask=0x03"), # RPQ_INSERTS, both pseudo-channels
    ("cas_rd",   "event=0x05,umask=0xcf"), # CAS_COUNT.RD
]
M2M_EVENTS = [
    ("prefcam_ins",   "event=0x56,umask=0x0f"),  # PREFCAM_INSERTS  (speculative reads)
    ("prefcam_drops", "event=0x58,umask=0x0f"),  # PREFCAM_DEMAND_DROPS
    ("imc_rd",        "event=0x24,umask=0x304"), # IMC_READS.ALL (the denominator)
    ("d2c_taken",     "event=0x16,umask=0x01"),  # DIRECT2CORE taken
]

# id, imc_cas_corner mode, cpu, node, requester
CORNERS = [
    ("C-host", "host_sfmiss", "s1", 1, "host core @S1 -> node-1 DRAM"),
    ("C-dev",  "dev_sfmiss",  "s1", 1, "CXL device RdCurr -> node-1 DRAM"),
    ("C-idle", "idle",        "s1", 1, "ambient floor"),
]

PROBES = ["cacheline_state", "imc_cas_corner", "imc_cas_worklo", "bw_run", "coh_runner"]
RIG_LOCK = "log/gdir_bw_lat/.rig.lock"
FREEZE_MSR = "0x2ff0"
PREFETCH_OFF = 0x2F


def die(m):
    print(m, file=sys.stderr); sys.exit(1)


def events():
    ev = [f"uncore_imc_{i}/{s}/" for _, s in IMC_EVENTS for i in range(N_IMC)]
    ev += [f"uncore_m2m_{i}/{s}/" for _, s in M2M_EVENTS for i in range(N_M2M)]
    return ",".join(ev)


def parse_perf(path):
    """-> {socket: {label: count}}.  The event field carries a comma, so match by
    substring rather than by column, and disambiguate the two PMUs by prefix."""
    out = {}
    try:
        txt = pathlib.Path(path).read_text(errors="replace")
    except OSError:
        return out
    for line in txt.splitlines():
        f = line.split(",")
        if len(f) < 3 or not f[0].startswith("S"):
            continue
        try:
            v = float(f[2])
        except ValueError:
            continue                       # <not counted> / <not supported>
        for pmu, table in (("uncore_imc_", IMC_EVENTS), ("uncore_m2m_", M2M_EVENTS)):
            if pmu not in line:
                continue
            for lab, spec in table:
                if spec in line:
                    out.setdefault(f[0], {}).setdefault(lab, 0.0)
                    out[f[0]][lab] += v
                    break
            break
    return out


def measure_dclk_ghz():
    """DCLK is fixed; read it ONCE, aggregate. --per-socket splits the single
    free-running instance across socket rows and halves it (plan_ab_probe.py)."""
    p = subprocess.run(["perf", "stat", "-a", "-x,", "-e",
                        "uncore_imc_free_running_0/dclk/", "sleep", "1"],
                       capture_output=True, text=True, timeout=30)
    for line in (p.stderr + "\n" + p.stdout).splitlines():
        if "dclk" in line:
            try:
                return float(line.split(",")[0]) / 1e9
            except (ValueError, IndexError):
                pass
    return float("nan")


def prefetch_off(cpus):
    """-> {cpu: as_found}.  Restore writes back what was READ: this host reads
    0x20, and writing 0x0 would ENABLE the AMP prefetcher (CLAUDE.md)."""
    saved = {}
    for c in sorted(set(cpus)):
        v = subprocess.run(["rdmsr", "-p", str(c), "0x1a4"],
                           capture_output=True, text=True).stdout.strip()
        if not v:
            continue
        saved[c] = v
        subprocess.run(["wrmsr", "-p", str(c), "0x1a4", hex(PREFETCH_OFF)],
                       stderr=subprocess.DEVNULL)
    return saved


def prefetch_restore(saved):
    for c, v in saved.items():
        subprocess.run(["wrmsr", "-p", str(c), "0x1a4", hex(int(v, 16))],
                       stderr=subprocess.DEVNULL)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default="log/d2c_return_path")
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--ops", type=float, default=3.0, help="millions of ops per corner")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--nlines", type=int, default=8192)
    ap.add_argument("--cpu-s1", type=int, default=36)
    ap.add_argument("--cosharer-s1", type=int, default=38)
    ap.add_argument("--cpu-s0", type=int, default=4)
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--reduce-only", default=None,
                    help="re-render report.txt from a finished run's perf.csv files, "
                         "measuring nothing")
    a = ap.parse_args(argv)

    if a.reduce_only:
        rd = pathlib.Path(a.reduce_only)
        man = json.loads((rd / "manifest.json").read_text())
        rows = []
        for cid, _m, _c, node, desc in CORNERS:
            for sub in sorted((rd / cid).glob("r*")):
                meta = json.loads((sub / "meta.json").read_text())
                rows.append(dict(cell=cid, rep=sub.name, ops=meta["ops"],
                                 window_s=meta["window_s"], desc=desc,
                                 counts=parse_perf(sub / "perf.csv").get(f"S{node}", {})))
        print(report(rd, rows, man.get("dclk_ghz", float("nan"))))
        return 0

    run_id = a.run_id or ("hc_spec_read_" + datetime.datetime.now().strftime("%Y%m%d_%H%M"))
    run_dir = pathlib.Path(a.out_dir) / run_id

    def corner_cmd(mode):
        return [os.path.join(a.bin_dir, "imc_cas_corner"), mode, str(a.ops),
                str(a.cpu_s1), "1", a.bdf, str(a.nlines), str(a.cosharer_s1), "S1"]

    if a.dry_run:
        print(json.dumps({"run_dir": str(run_dir), "corners": [c[0] for c in CORNERS],
                          "reps": a.reps}, indent=1))
        for cid, mode, _c, _n, _d in CORNERS:
            print(f"[{cid}] perf stat -a --per-socket -x, -e <{len(events().split(','))} events> -- "
                  + " ".join(corner_cmd(mode)))
        return 0

    if os.geteuid() != 0:
        die("needs root (sudo python3 hc_spec_read.py ...)")
    os.chdir(REPO)
    for p in PROBES:
        if subprocess.run(["pgrep", "-x", p], capture_output=True).returncode == 0:
            die(f"REFUSED: {p} is running -- it owns the CHA PMON and/or the FPGA")
    if subprocess.run(["flock", "-n", RIG_LOCK, "true"]).returncode != 0:
        die(f"REFUSED: the box-wide rig lock {RIG_LOCK} is held")
    msr = subprocess.run(["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()
    if "2f" in msr:
        die("REFUSED: MSR 0x1a4 reads 0x2f somewhere -- a killed run left the prefetchers off")
    run_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run(["setpci", "-s", a.bdf, "COMMAND=0x006"], stderr=subprocess.DEVNULL)

    dclk = measure_dclk_ghz()
    man = dict(run_id=run_id, argv=sys.argv, args=vars(a), dclk_ghz=dclk,
               imc_events=IMC_EVENTS, m2m_events=M2M_EVENTS,
               msr_1a4_before_run=sorted(set(msr)),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True,
                                      text=True).stdout.strip(),
               start=datetime.datetime.now().isoformat())
    pf = prefetch_off((a.cpu_s1, a.cosharer_s1))
    man["arm_msr_1a4_as_found"] = {str(k): v for k, v in pf.items()}
    rows = []
    try:
        for rep in range(1, a.reps + 1):
            for cid, mode, _cpu, node, desc in CORNERS:
                out = run_dir / cid / f"r{rep}"
                out.mkdir(parents=True, exist_ok=True)
                for c in (0, 32):
                    subprocess.run(["wrmsr", "-p", str(c), FREEZE_MSR, "0"],
                                   stderr=subprocess.DEVNULL)
                cmd = (["perf", "stat", "-a", "--per-socket", "-x,", "-e", events(),
                        "-o", str(out / "perf.csv"), "--"] + corner_cmd(mode))
                t0 = time.time()
                p = subprocess.run(cmd, capture_output=True, text=True, timeout=900)
                wall = time.time() - t0
                (out / "stdout.txt").write_text(p.stdout)
                (out / "stderr.txt").write_text(p.stderr)
                ops = 0
                for line in p.stdout.splitlines():
                    if line.strip().isdigit():
                        ops = int(line.strip())
                (out / "meta.json").write_text(json.dumps(
                    {"ops": ops, "window_s": round(wall, 3), "mode": mode,
                     "node": node, "rc": p.returncode, "desc": desc}, indent=1))
                counts = parse_perf(out / "perf.csv")
                rows.append(dict(cell=cid, rep=rep, ops=ops, window_s=wall,
                                 counts=counts.get(f"S{node}", {}), desc=desc))
                print(f"  [{cid} r{rep}] rc={p.returncode} ops={ops} {wall:.1f}s", flush=True)
    finally:
        prefetch_restore(pf)
        for c in (0, 32):
            subprocess.run(["wrmsr", "-p", str(c), FREEZE_MSR, "0"], stderr=subprocess.DEVNULL)
        man["msr_1a4_after_run"] = sorted(set(subprocess.run(
            ["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()))
        man["end"] = datetime.datetime.now().isoformat()
        (run_dir / "manifest.json").write_text(json.dumps(man, indent=1))
    print(report(run_dir, rows, dclk))
    return 0


def report(run_dir, rows, dclk):
    """Per-corner medians over reps, plus the H-C verdict."""
    by = {}
    for r in rows:
        by.setdefault(r["cell"], []).append(r)

    def med(cell, fn):
        v = [fn(r) for r in by.get(cell, []) if fn(r) is not None]
        return statistics.median(v) if v else None

    def per_op(lab):
        return lambda r: (r["counts"].get(lab, 0.0) / r["ops"]) if r["ops"] else None

    def rate(lab):
        return lambda r: (r["counts"].get(lab, 0.0) / r["window_s"]) if r["window_s"] else None

    def rpq_ns(r):
        c = r["counts"]
        ins = c.get("rpq_ins", 0.0)
        if not ins or not dclk or dclk != dclk:
            return None
        return ((c.get("rpq_occ0", 0.0) + c.get("rpq_occ1", 0.0)) / ins) / dclk

    L = [f"hc_spec_read -- {run_dir}",
         "H-C: does the home launch its speculative memory read later for a device request?",
         f"DCLK = {dclk:.4f} GHz;  counters read on the HOME socket (S1)", ""]
    hdr = ("cell", "ops/s", "imc_rd/op", "prefcam_ins/op", "prefcam_drop/op",
           "d2c_taken/op", "cas_rd/op", "rpq_ins/op", "RPQ_ns")
    L.append("  " + "".join(f"{h:>16s}" for h in hdr))
    for cid, _m, _c, _n, _d in CORNERS:
        if cid not in by:
            continue
        vals = [cid,
                f"{med(cid, lambda r: r['ops'] / r['window_s']):.0f}",
                f"{med(cid, per_op('imc_rd')):.4f}",
                f"{med(cid, per_op('prefcam_ins')):.4f}",
                f"{med(cid, per_op('prefcam_drops')):.4f}",
                f"{med(cid, per_op('d2c_taken')):.4f}",
                f"{med(cid, per_op('cas_rd')):.4f}",
                f"{med(cid, per_op('rpq_ins')):.4f}",
                ("n/a" if med(cid, rpq_ns) is None else f"{med(cid, rpq_ns):.1f}")]
        L.append("  " + "".join(f"{v:>16s}" for v in vals))
    L.append("")

    h, d, i = (per_op("prefcam_ins"), None, None)
    ph, pd = med("C-host", h), med("C-dev", h)
    ih, idv = med("C-host", per_op("imc_rd")), med("C-dev", per_op("imc_rd"))
    L.append("== H-C verdict ==")
    if ph is None or pd is None:
        L.append("  no data")
    else:
        # normalise by DRAM reads, not by ops: the two corners do not issue the
        # same number of memory reads per op.
        rh = ph / ih if ih else float("nan")
        rd = pd / idv if idv else float("nan")
        L.append(f"  speculative reads per DRAM read:  host {rh:.4f}   device {rd:.4f}")
        # A real speculative read is ~1 per DRAM read. Anything at the 0.0x level
        # is the M2M's prefetch CAM idling, not a speculation policy -- the first
        # cut of this threshold was 0.05 and put a 0.056 reading in the wrong
        # branch, which is the sort of thing that turns a dead hypothesis into a
        # live one on a rounding error.
        if max(rh, rd) < 0.10:
            L.append("  NEITHER class speculates on this part -> H-C is DEAD: there is no")
            L.append("  speculative read whose launch point could differ. The device's extra")
            L.append("  ~30 ns is not a lost overlap at the home.")
        elif rh > 2 * rd and rh > 0.2:
            L.append("  the HOST speculates and the device does not -> H-C is ALIVE and is a")
            L.append("  live explanation of the residual. Next: is the gap the size of one")
            L.append("  directory/SF lookup?")
        elif rd > 2 * rh and rd > 0.2:
            L.append("  the DEVICE speculates MORE than the host -> H-C is dead in the stated")
            L.append("  direction; report the inversion, do not reinterpret it here.")
        else:
            L.append("  both classes speculate at the same rate -> H-C is DEAD: the launch")
            L.append("  point is not what differs.")
    L.append("")
    L.append("  RPQ_ns is Little's law over an UNMATCHED load (the two corners run at")
    L.append("  different rates), so it is a sanity control on the memory side only and")
    L.append("  must not be quoted as a per-corner latency.")
    txt = "\n".join(L) + "\n"
    (run_dir / "report.txt").write_text(txt)
    return txt


if __name__ == "__main__":
    sys.exit(main())
