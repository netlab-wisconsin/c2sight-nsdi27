#!/usr/bin/env python3
"""Phase-0 per-core CXL-bridge latency probe.

Question: does a core's mesh position show up in the latency of requests
that transit the CXL bridge tile? For every S1 physical core, measure
three read corners (all S1-side, no UPI anywhere in the path):

  base   S1.S1_I.S1_R    local DRAM read           (no bridge)
  hdm    HDM.S1_I.S1_R   CXL.mem read              (through the bridge)
  snoop  S1.CXL_S.S1_R   device-S snooped read     (CXL.cache snoop
                          through the bridge, the 437-corner)

Per (core, corner): median latency, in-situ hot_ns floor, and the
net = median - hot floor. The bridge-path signal is
net(hdm|snoop) - net(base) per core; a flat profile across cores kills
the heatmap idea (Phase-0 gate).

Controls: cpufreq governor+min_freq pinned on all measured cores
(sweep's pin_governors), 3 s warm spin per core right before its
corners (PCU grants turbo only after ~2.5 s sustained load), and the
uncore ratio (MSR 0x620) pinned min=max for the whole run so mesh-hop
latency is not modulated by uncore DVFS. All restored on exit.

Run as root:  sudo python3 python/experiments/latency_breakdown/percore_latency_probe.py
"""

import argparse, csv, os, statistics, subprocess, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "cacheline_latency"))
import cacheline_state_lat_sweep as sw   # pin_governors / restore_governors / warm_cpus

CORNERS = [
    # tag,    home,  start-node, start-state
    ("base",  "S1",  "S1",       "I"),
    ("hdm",   "HDM", "S1",       "I"),
    ("snoop", "S1",  "CXL",      "S"),
]

UNCORE_MSR = 0x620
PMON_FREEZE_MSR = 0x2FF0
SOCKET_CPUS = (0, 32)        # one cpu per socket for per-socket MSRs


def run(cmd, **kw):
    return subprocess.run(cmd, check=True, capture_output=True, text=True, **kw)


def rdmsr(cpu, msr):
    return int(run(["rdmsr", "-p", str(cpu), hex(msr)]).stdout.strip(), 16)


def wrmsr(cpu, msr, val):
    run(["wrmsr", "-p", str(cpu), hex(msr), hex(val)])


def pin_uncore():
    """Pin uncore min ratio = max ratio on both sockets; return saved values."""
    saved = {}
    for cpu in SOCKET_CPUS:
        val = rdmsr(cpu, UNCORE_MSR)
        saved[cpu] = val
        maxr = val & 0x7F
        wrmsr(cpu, UNCORE_MSR, (val & ~0x7F00) | (maxr << 8))
        print(f"uncore pin: socket cpu{cpu} 0x620 {val:#x} -> min=max={maxr}")
    return saved


def restore_uncore(saved):
    for cpu, val in saved.items():
        try:
            wrmsr(cpu, UNCORE_MSR, val)
        except Exception as e:
            print(f"WARN: restore uncore cpu{cpu}: {e}")


def parse_latencies(case_dir):
    """Return (n, med, p25, p75, hot_med, mismatches) from latencies.csv."""
    lat, hot, mism = [], [], 0
    with open(os.path.join(case_dir, "latencies.csv")) as f:
        for row in csv.DictReader(f):
            lat.append(float(row["latency_ns"]))
            hot.append(float(row["hot_ns"]))
            if row["status"] != "ok":
                mism += 1
    lat.sort()
    n = len(lat)
    q = statistics.quantiles(lat, n=4) if n >= 4 else [lat[0]] * 3
    return (n, statistics.median(lat), q[0], q[2], statistics.median(hot), mism)


def run_corner(args, core, tag, home, snode, sstate, out_dir):
    cmd = [os.path.join(args.bin_dir, "cacheline_state_latency"),
           "--home", home, "--start-node", snode, "--start-state", sstate,
           "--op-node", "S1", "--op", "R",
           "--tests", str(args.tests), "--iters", str(args.iters),
           "--pmon-reps", "1", "--cpu-s1", str(core),
           "--prefetch", "off", "--bdf", args.bdf, "--out-dir", out_dir]
    os.makedirs(out_dir, exist_ok=True)
    for attempt in (1, 2):
        try:
            subprocess.run(cmd, timeout=args.timeout, check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
            return True
        except subprocess.TimeoutExpired:
            print(f"  cpu{core} {tag}: TIMEOUT (attempt {attempt})")
        except subprocess.CalledProcessError as e:
            print(f"  cpu{core} {tag}: rc={e.returncode} (attempt {attempt})")
        if attempt == 1 and snode == "CXL":
            print(f"  cpu{core} {tag}: tgen reset ladder + retry")
            subprocess.run([os.path.join(args.bin_dir, "tgen_test"),
                            args.bdf, "--reset-only"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--cores", default="32-63", help="S1 physical cores, e.g. 32-63")
    ap.add_argument("--tests", type=int, default=16)
    ap.add_argument("--iters", type=int, default=64)
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--warm-secs", type=int, default=3)
    ap.add_argument("--jitter-cores", default="33,47,62",
                    help="cores re-measured a 2nd time for run-to-run jitter")
    args = ap.parse_args()

    if os.geteuid() != 0:
        sys.exit("run as root (cpufreq sysfs, wrmsr, MMIO)")

    lo, hi = (int(x) for x in args.cores.split("-"))
    cores = list(range(lo, hi + 1))
    jitter = [int(x) for x in args.jitter_cores.split(",") if x]
    out = args.out_dir or f"log/bridge_percore_{time.strftime('%Y%m%d_%H%M%S')}"
    os.makedirs(out, exist_ok=True)
    print(f"out: {out}  cores: {cores[0]}-{cores[-1]}  "
          f"samples/corner: {args.tests * args.iters}")

    run(["setpci", "-s", args.bdf, "COMMAND=0x006"])
    prev_gov = sw.pin_governors(cores)
    saved_uncore = pin_uncore()

    rows = []
    try:
        plan = [(c, 1) for c in cores] + [(c, 2) for c in jitter]
        for core, rep in plan:
            sw.warm_cpus([core], seconds=args.warm_secs)   # blocks until done
            for tag, home, snode, sstate in CORNERS:
                d = os.path.join(out, f"cpu{core:02d}_rep{rep}", tag)
                t0 = time.time()
                ok = run_corner(args, core, tag, home, snode, sstate, d)
                if not ok:
                    rows.append([core, rep, tag] + [None] * 6)
                    continue
                n, med, p25, p75, hot, mism = parse_latencies(d)
                rows.append([core, rep, tag, n, round(med, 1), round(p25, 1),
                             round(p75, 1), round(hot, 1), mism])
                print(f"  cpu{core} rep{rep} {tag:5s}: med={med:7.1f} "
                      f"hot={hot:5.1f} net={med - hot:7.1f} "
                      f"iqr=[{p25:.1f},{p75:.1f}] n={n} mism={mism} "
                      f"({time.time() - t0:.0f}s)")
    finally:
        sw.restore_governors(prev_gov)
        restore_uncore(saved_uncore)
        for cpu in SOCKET_CPUS:   # cacheline_state_latency leaves PMON frozen
            try:
                wrmsr(cpu, PMON_FREEZE_MSR, 0)
            except Exception:
                pass

    with open(os.path.join(out, "summary.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["core", "rep", "corner", "n", "median_ns", "p25_ns",
                    "p75_ns", "hot_ns", "mismatches"])
        w.writerows(rows)
    print(f"summary: {out}/summary.csv")


if __name__ == "__main__":
    main()
