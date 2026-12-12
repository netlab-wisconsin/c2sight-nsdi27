#!/usr/bin/env python3
"""Step 1 of the host-S read-home asymmetry mechanism probe: HitMe hit vs miss.

doc/opened_issues/host_s_read_home_asymmetry.md. The two production corners are
both device-built and already differ:
    S0.S0_S.S1_R  (home S0)  ~119 ns  FAST
    S1.S1_S.S0_R  (home S1)  ~154 ns  SLOW
Hypothesis: the FAST corner HitMe-HITS at its home (the device's construction
RdShared left a warm remote-sharer directory entry), the SLOW corner HitMe-
MISSES (device is local to S1 -> tracked in the SF, no remote-sharer HitMe
entry; the S0 reader is the first remote access) -> the +28 ns is a HitMe-miss
DRAM directory fetch.

Both corners use bin/hitme_dir_probe --corner device (no evict needed); only
the home/cpu placement differs. The wrapper brackets ONLY the read sweep with
per-socket PMON and reports each corner's HOME-socket counters:

    unc_cha_hitme_lookup.read     read lookups
    unc_cha_hitme_hit.ex_rds      remote-read HIT
    unc_cha_hitme_miss.read_or_inv  read MISS
    unc_cha_dir_lookup.no_snp     directory lookup (no snoop)
    unc_m_cas_count.rd/.wr        home iMC DRAM access (corroborates miss->DRAM)

Expect: FAST(home S0) hit~1 miss~0 ; SLOW(home S1) hit~0 miss~1.

NOTE: if a cha_mon tool ran before, unfreeze first:
  sudo wrmsr -p 0 0x2ff0 0; sudo wrmsr -p 32 0x2ff0 0

Usage: sudo python3 python/experiments/host_directory/hitme_dir_probe.py [--trials K]
           [--pages 64] [--rounds 8]
"""

import argparse
import datetime
import pathlib
import re
import signal
import subprocess
import sys
import time

IMC = [f"uncore_imc_{i}/event=0x05,umask=0xcf/" for i in range(8)] + \
      [f"uncore_imc_{i}/event=0x05,umask=0xf0/" for i in range(8)]
CHA = ["unc_cha_hitme_lookup.read", "unc_cha_hitme_hit.ex_rds",
       "unc_cha_hitme_miss.read_or_inv", "unc_cha_dir_lookup.no_snp"]
EVENTS = ",".join(IMC + CHA)

MATCH = [
    ("umask=0xcf", "imc_rd"),
    ("umask=0xf0", "imc_wr"),
    ("hitme_lookup.read", "hitme_lookup"),
    ("hitme_hit.ex_rds", "hitme_hit"),
    ("hitme_miss.read_or_inv", "hitme_miss"),
    ("dir_lookup.no_snp", "dir_nosnp"),
]
KEYS = [k for _, k in MATCH]

# (label, binary args, HOME socket to report)
CASES = [
    ("idle", None, None),
    ("fast_S0.S0_S.S1_R",
     ["--corner", "device", "--node", "0", "--keeper-cpu", "0", "--read-cpu", "32"], "S0"),
    ("slow_S1.S1_S.S0_R",
     ["--corner", "device", "--node", "1", "--keeper-cpu", "32", "--read-cpu", "0"], "S1"),
]


def parse_perf_csv(path):
    out = {}
    for raw in pathlib.Path(path).read_text().splitlines():
        f = raw.split(",")
        if len(f) < 5 or not f[0].startswith("S"):
            continue
        key = next((k for sub, k in MATCH if sub in raw), None)
        if key is None:
            continue
        try:
            n = float(f[2])
        except ValueError:
            continue
        out.setdefault(f[0], {k: 0.0 for k in KEYS})[key] += n
    return out


class GatedPerf:
    """perf stat -a DISABLED (--delay=-1), toggled via control fd so only the
    enable..disable spans (read sweeps) are counted."""

    def __init__(self, perf_out):
        import os
        self.os = os
        self.ctl_r, self.ctl_w = os.pipe()
        self.ack_r, self.ack_w = os.pipe()
        self.window = 0.0
        self._t0 = None
        self.proc = subprocess.Popen(
            ["perf", "stat", "-a", "--per-socket", "-x,", "-e", EVENTS,
             "--delay=-1", "--control", f"fd:{self.ctl_r},{self.ack_w}",
             "-o", str(perf_out)],
            pass_fds=(self.ctl_r, self.ack_w))
        time.sleep(0.3)

    def _cmd(self, c):
        self.os.write(self.ctl_w, c + b"\n")
        self.os.read(self.ack_r, 8)

    def enable(self):
        self._cmd(b"enable")
        self._t0 = time.time()

    def disable(self):
        self._cmd(b"disable")
        if self._t0 is not None:
            self.window += time.time() - self._t0
            self._t0 = None

    def stop(self):
        self.proc.send_signal(signal.SIGINT)
        self.proc.wait(timeout=30)
        for fd in (self.ctl_r, self.ctl_w, self.ack_r, self.ack_w):
            try:
                self.os.close(fd)
            except OSError:
                pass


def run_case(args, label, extra, run_dir, trial):
    tag = f"{label}_t{trial}"
    perf_out = run_dir / f"perf_{tag}.csv"

    if extra is None:                                  # idle background
        gp = GatedPerf(perf_out)
        gp.enable(); time.sleep(2.0); gp.disable(); gp.stop()
        return "FIRED lines=0 median_ns=0", parse_perf_csv(perf_out), gp.window

    cmd = [str(pathlib.Path(args.bin_dir) / "hitme_dir_probe"), args.bdf,
           "--pages", str(args.pages), "--rounds", str(args.rounds)] + extra
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, bufsize=1)
    fired = None
    gp = None
    try:
        ready = None
        for line in proc.stdout:
            if line.startswith("READY"):
                ready = line.strip()
                break
            if line.startswith("rdshared") or line.startswith("flush"):
                print(f"    [ERR] {tag}: {line.strip()}")
        if ready is None:
            raise RuntimeError(f"{tag}: no READY")
        m = re.search(r"node=(\d+) got_node=(-?\d+)", ready)
        if m and m.group(1) != m.group(2):
            print(f"    [WARN] {tag}: buffer on node {m.group(2)}, "
                  f"wanted {m.group(1)} — case invalid!")

        gp = GatedPerf(perf_out)
        proc.stdin.write("\n"); proc.stdin.flush()
        for line in proc.stdout:
            if line.startswith("SEEDED"):
                gp.enable()
                proc.stdin.write("\n"); proc.stdin.flush()
            elif line.startswith("READROUND"):
                gp.disable()
                proc.stdin.write("\n"); proc.stdin.flush()
            elif line.startswith("FIRED"):
                fired = line.strip()
                break
            elif line.startswith("rdshared") or line.startswith("flush"):
                print(f"    [ERR] {tag}: {line.strip()}")
        if fired is None:
            raise RuntimeError(f"{tag}: died in FIRE")
        gp.stop()
        proc.stdin.write("\n"); proc.stdin.flush()
        proc.wait(timeout=300)
    finally:
        if gp is not None and gp.proc.poll() is None:
            gp.proc.kill()
        if proc.poll() is None:
            proc.kill()

    return fired, parse_perf_csv(perf_out), gp.window


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--pages", type=int, default=64)
    ap.add_argument("--rounds", type=int, default=8)
    ap.add_argument("--trials", type=int, default=3)
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default="log")
    args = ap.parse_args()

    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    run_dir = pathlib.Path(args.out_dir) / f"hitme_dir_probe_{ts}"
    run_dir.mkdir(parents=True, exist_ok=True)
    home_of = {lbl: home for lbl, _, home in CASES}
    print(f"[hitme] run dir: {run_dir}  pages={args.pages} rounds={args.rounds} "
          f"({args.pages * 64 * args.rounds} reads/corner/trial)")
    print("[hitme] STEP 1: HitMe hit vs miss at each corner's HOME socket "
          "(both device-built)")
    print("[hitme] expect  FAST(home S0): hit~1 miss~0 ;  SLOW(home S1): hit~0 miss~1")

    rows = []
    for t in range(args.trials):
        for label, extra, home in CASES:
            fired, counts, window = run_case(args, label, extra, run_dir, t)
            m = re.search(r"lines=(\d+)", fired)
            lines = int(m.group(1)) if m else 0
            lat = re.search(r"median_ns=(\d+)", fired)
            med = int(lat.group(1)) if lat else 0
            rows.append((label, t, lines, med, window, counts, home))
            rep = counts.get(home, {}) if home else {}
            tag = f"{label}[{home}]" if home else label
            print(f"  {tag:>22} t{t}: lines={lines:6d} med={med:4d}ns "
                  f"(win {window:5.2f}s) | "
                  f"lkup={rep.get('hitme_lookup',0):8.0f} hit={rep.get('hitme_hit',0):8.0f} "
                  f"miss={rep.get('hitme_miss',0):8.0f} dirNS={rep.get('dir_nosnp',0):8.0f} "
                  f"imcRD={rep.get('imc_rd',0):9.0f}")

    csv = run_dir / "summary.csv"
    with csv.open("w") as f:
        f.write("case,trial,lines,med_ns,window_s,socket," + ",".join(KEYS) + "\n")
        for label, t, lines, med, window, counts, _ in rows:
            for sock in ("S0", "S1"):
                c = counts.get(sock, {})
                f.write(f"{label},{t},{lines},{med},{window:.3f},{sock}," +
                        ",".join(f"{c.get(k,0):.0f}" for k in KEYS) + "\n")
    print(f"[hitme] wrote {csv}")

    # idle background rate per socket
    import statistics
    idle = [r for r in rows if r[0] == "idle" and r[4] > 0]
    rates = {}
    for sock in ("S0", "S1"):
        for k in KEYS:
            vals = [r[5].get(sock, {}).get(k, 0) / r[4] for r in idle]
            rates[(sock, k)] = statistics.median(vals) if vals else 0.0

    show = ("hitme_lookup", "hitme_hit", "hitme_miss", "dir_nosnp", "imc_rd")
    print(f"\n[hitme] HOME-socket net per op (idle-subtracted, median over trials):")
    print(f"  {'corner':>22} {'home':>4} {'med_ns':>6} | " +
          " ".join(f"{k:>13}" for k in show))
    for label, _, home in CASES:
        if home is None:
            continue
        sel = [r for r in rows if r[0] == label and r[2] > 0]
        if not sel:
            continue
        meds = [statistics.median(
                    (r[5].get(home, {}).get(k, 0) - rates[(home, k)] * r[4]) / r[2]
                    for r in sel) for k in show]
        med_ns = statistics.median(r[3] for r in sel)
        print(f"  {label:>22} {home:>4} {med_ns:6.0f} | " +
              " ".join(f"{v:13.3f}" for v in meds))
    print("\n  VERDICT: FAST should show hit≈1 miss≈0; SLOW should show hit≈0 miss≈1.")
    print("  If SLOW also has imc_rd≈+1 over FAST, the miss fetches the directory from DRAM.")


if __name__ == "__main__":
    sys.exit(main())
