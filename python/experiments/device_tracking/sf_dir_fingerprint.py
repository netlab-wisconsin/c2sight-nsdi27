#!/usr/bin/env python3
"""T4 driver — iMC write fingerprint (directory vs SF device tracking).

Runs bin/sf_dir_fingerprint once per (mode, hint) case and brackets the FIRE
phase with `perf stat` on all 16 iMC CAS counters (8 channels x read/write,
aggregated per socket). See doc/opened_issues/s_r_insights.md §5 T4.

Protocol with the binary (stdin-gated):
    binary: setup (alloc+clflush)        <- noisy, NOT measured
    binary: "READY ..."                  -> we start perf, settle, poke stdin
    binary: FIRE (the measured window)
    binary: "FIRED ..."                  -> we settle, SIGINT perf, poke stdin

Cases (in run order):
    idle            noise floor
    hostread        S1 core reads S0 lines once  -> positive control: remote
                    reads are known to update the in-memory directory (WR>0)
    devread/curr    RdCurr, non-allocating       -> negative control (WR~0)
    devread/shared  RdShared, sets device bit    -> THE TEST
Decision: devread/shared WR ~= RD  -> in-memory directory tracks the device.
          devread/shared WR ~= 0 (while hostread shows WR) -> on-die SF.

Usage: sudo python3 python/sf_dir_fingerprint.py [--bdf B] [--pages N]
           [--trials K] [--bin-dir bin] [--out-dir results]
"""

import argparse
import datetime
import pathlib
import re
import signal
import subprocess
import sys
import time

LINE = 64
MIB = 1024 * 1024
# Raw encodings (from /sys/.../uncore_imc_0/events/cas_count_*): the named
# aliases carry a MiB unit+scale and perf's CSV prints scaled values with
# only 2 decimals, flooring small counts to 0.00. Raw configs count in
# integer CAS (64 B) units.
EV_RD = "event=0x05,umask=0xcf"   # cas_count_read
EV_WR = "event=0x05,umask=0xf0"   # cas_count_write
EVENTS = ",".join(f"uncore_imc_{i}/{ev}/"
                  for i in range(8) for ev in (EV_RD, EV_WR))

CASES = [  # (label, extra binary args)
    ("idle",           ["--mode", "idle"]),
    ("hostread",       ["--mode", "hostread"]),
    ("devread_curr",   ["--mode", "devread", "--hint", "curr"]),
    ("devread_shared", ["--mode", "devread", "--hint", "shared"]),
    # --- t_devX test (buffer on S1 DRAM; read S1.CXL_S.{S0,S1}_R) ---
    # seedread = per page: device RdShared (device->S) then host-read it.
    # Difference seedread_s0 - seedread_s1 cancels the seed: residual is the
    # remote-vs-local host-read DRAM accesses at S1's iMC. +1 RD/line => the
    # remote read does an extra serial in-memory-directory DRAM read (=t_devX).
    ("seedread_s0",    ["--mode", "seedread", "--hint", "shared", "--node", "1", "--pin-cpu", "0"]),
    ("seedread_s1",    ["--mode", "seedread", "--hint", "shared", "--node", "1", "--pin-cpu", "32"]),
    ("plain_s0",       ["--mode", "hostread", "--node", "1", "--pin-cpu", "0"]),
    ("plain_s1",       ["--mode", "hostread", "--node", "1", "--pin-cpu", "32"]),
    ("seedonly",       ["--mode", "devread", "--hint", "shared", "--node", "1", "--pin-cpu", "0"]),
    # --- Plan A: is the device EXTERNAL for the S1 in-memory directory? ---
    # iMC write-fingerprint (T4 method) on S1-homed lines. device RdShared of an
    # S1-homed line: if it writes the S1 directory (S1 CAS_WR ~1/line, like a
    # remote-socket reader) -> device is external for the dir even on its own
    # socket. If S1 CAS_WR ~0 -> tracked in S1's SF only (in-socket).
    ("A_devS_n1",    ["--mode", "devread",  "--hint", "shared", "--node", "1"]),                 # TEST  -> S1 WR
    ("A_devCurr_n1", ["--mode", "devread",  "--hint", "curr",   "--node", "1"]),                 # neg   -> S1 WR ~0
    ("A_s0read_n1",  ["--mode", "hostread", "--node", "1", "--pin-cpu", "0"]),                   # pos   -> S1 WR ~1 (remote sharer)
    ("A_devS_n0",    ["--mode", "devread",  "--hint", "shared", "--node", "0"]),                 # T4 xcheck -> S0 WR ~1.2
]


def parse_perf_csv(path):
    """Sum CAS read/write per socket from `perf stat -x, --per-socket -o`.

    Raw-config events have no unit column, so the line shape is
    S0,1,12345,,uncore_imc_3/event=0x05,umask=0xcf/,...  (the comma inside
    the event spec splits the field, so match by umask substring instead of
    a column index). Counts are already in CAS (64 B line) units."""
    out = {}
    runtimes = []
    for raw in pathlib.Path(path).read_text().splitlines():
        f = raw.split(",")
        if len(f) < 5 or not f[0].startswith("S"):
            continue
        if "umask=0xcf" in raw:
            key = "read"
        elif "umask=0xf0" in raw:
            key = "write"
        else:
            continue
        try:
            n = float(f[2])
        except ValueError:
            continue  # <not counted> etc.
        d = out.setdefault(f[0], {"read": 0.0, "write": 0.0})
        d[key] += n
        m = re.search(r"/,(\d+),", raw)
        if m:
            runtimes.append(int(m.group(1)) / 1e9)
    window = sorted(runtimes)[len(runtimes)//2] if runtimes else 0.0
    return out, window


def run_case(args, label, extra, run_dir, trial):
    tag = f"{label}_t{trial}"
    perf_out = run_dir / f"perf_{tag}.csv"
    binlog = run_dir / f"binary_{tag}.log"

    cmd = [str(pathlib.Path(args.bin_dir) / "sf_dir_fingerprint"), args.bdf,
           "--pages", str(args.pages)] + extra
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, bufsize=1)
    ready = fired = None
    try:
        for line in proc.stdout:
            binlog.open("a").write(line)
            if line.startswith("READY"):
                ready = line.strip()
                break
        if ready is None:
            raise RuntimeError(f"{tag}: binary exited before READY")

        perf = subprocess.Popen(
            ["perf", "stat", "-a", "--per-socket", "-x,", "-e", EVENTS,
             "-o", str(perf_out)])
        time.sleep(0.2)                       # let perf program the counters
        proc.stdin.write("\n"); proc.stdin.flush()

        for line in proc.stdout:
            binlog.open("a").write(line)
            if line.startswith("FIRED"):
                fired = line.strip()
                break
        if fired is None:
            raise RuntimeError(f"{tag}: binary died during FIRE")

        time.sleep(0.2)                       # let in-flight CAS drain
        perf.send_signal(signal.SIGINT)
        perf.wait(timeout=30)
        proc.stdin.write("\n"); proc.stdin.flush()
        proc.wait(timeout=60)
    finally:
        if proc.poll() is None:
            proc.kill()

    counts, window = parse_perf_csv(perf_out)
    return ready, fired, counts, window


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--pages", type=int, default=2048)
    ap.add_argument("--trials", type=int, default=3)
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default="results")
    ap.add_argument("--cases", default=None,
                    help="comma list to restrict (idle,hostread,devread_curr,devread_shared)")
    args = ap.parse_args()

    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    run_dir = pathlib.Path(args.out_dir) / f"sf_dir_fingerprint_{ts}"
    run_dir.mkdir(parents=True, exist_ok=True)
    print(f"[t4] run dir: {run_dir}   pages={args.pages} "
          f"(expect {args.pages * 64} line-reads per fire)")

    cases = CASES
    if args.cases:
        keep = set(args.cases.split(","))
        cases = [c for c in CASES if c[0] in keep]

    rows = []
    for t in range(args.trials):
        for label, extra in cases:
            ready, fired, counts, window = run_case(args, label, extra, run_dir, t)
            s0 = counts.get("S0", {"read": 0, "write": 0})
            s1 = counts.get("S1", {"read": 0, "write": 0})
            m = re.search(r"lines=(\d+) elapsed_ms=([\d.]+)", fired)
            lines_fired, ms = (int(m.group(1)), float(m.group(2))) if m else (0, 0.0)
            rows.append((label, t, lines_fired, ms, window,
                         s0["read"], s0["write"], s1["read"], s1["write"]))
            print(f"  {label:>15} t{t}: fired={lines_fired:7d} lines in {ms:8.1f} ms "
                  f"(win {window:5.2f} s) | "
                  f"S0 rd={s0['read']:10.0f} wr={s0['write']:10.0f} | "
                  f"S1 rd={s1['read']:10.0f} wr={s1['write']:10.0f}   (CAS, 64B units)")
            if "fail=0" not in fired and "fail" in fired:
                print(f"    [warn] {fired}")

    csv = run_dir / "summary.csv"
    with csv.open("w") as f:
        f.write("case,trial,lines_fired,elapsed_ms,window_s,"
                "s0_cas_rd,s0_cas_wr,s1_cas_rd,s1_cas_wr\n")
        for r in rows:
            f.write(",".join(str(x) for x in r) + "\n")
    print(f"[t4] wrote {csv}")

    # Verdict: idle gives a background RATE; every other case subtracts
    # rate*window from its counts, then normalizes per fired line.
    import statistics
    idle = [r for r in rows if r[0] == "idle" and r[4] > 0]
    if idle:
        rd_rate = statistics.median(r[5] / r[4] for r in idle)
        wr_rate = statistics.median(r[6] / r[4] for r in idle)
        print(f"\n[t4] S0 idle rates: rd={rd_rate:.0f}/s wr={wr_rate:.0f}/s; "
              f"net-per-line medians:")
        for label, *_ in CASES:
            sel = [r for r in rows if r[0] == label and r[2] > 0]
            if not sel:
                continue
            net_rd = statistics.median((r[5] - rd_rate * r[4]) / r[2] for r in sel)
            net_wr = statistics.median((r[6] - wr_rate * r[4]) / r[2] for r in sel)
            spread_wr = [round((r[6] - wr_rate * r[4]) / r[2], 2) for r in sel]
            print(f"  {label:>15}: S0 rd/line={net_rd:6.2f}  wr/line={net_wr:6.2f}"
                  f"   (wr trials: {spread_wr})")
        print("  directory tracking of the stream -> wr/line ~ 1; SF/on-die -> wr/line ~ 0")


if __name__ == "__main__":
    sys.exit(main())
