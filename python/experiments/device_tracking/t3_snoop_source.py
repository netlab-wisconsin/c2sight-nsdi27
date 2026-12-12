#!/usr/bin/env python3
"""T3 driver — which socket issues the device snoop? (cxl_s_r_problem.md §5)

Runs bin/t3_snoop_source per (corner, reader) case, bracketing the FIRE
window (a permuted read sweep over `lines` lines) with per-socket CHA PMON.

Cases x predictions (two-structure model §4.1 vs home-directory model):
    corner=baseline read=S1   ~290 ns, no extra snoops anywhere
    corner=cxl_s    read=S1   ~454 ns, +1 snoop/line on S1 (model) or S0 (dir)
    corner=cxl_s    read=S0   ~117 ns, no snoop (model) or +1 on S0 (dir)
    corner=baseline read=S0   ~115 ns, clean local reference

The idle case calibrates background CHA rates (same rate-normalization as
sf_dir_fingerprint.py). NOTE: unfreeze the uncore first if a cha_mon-based
tool ran before (sudo wrmsr -p 0 0x2ff0 0; sudo wrmsr -p 32 0x2ff0 0).

Usage: sudo python3 python/t3_snoop_source.py [--trials K] [--pages 16]
"""

import argparse
import datetime
import pathlib
import re
import signal
import subprocess
import sys
import time

# Decisive discriminator (raised 2026-06-11): does the forced device snoop
# come from a CHA SNOOP-FILTER hit or an in-memory DIRECTORY lookup, and on
# WHICH socket? Exactly 4 CHA events = 4 general counters per box -> no perf
# multiplexing.
#   sf_h  : snoop-filter lookup HIT, any state — the SF-tracks-device signal
#   sf_s  : snoop-filter hit, S state
#   dir_lookup.snp : in-memory directory lookups that demand a snoop
#   dir_update.ha  : directory writes (T4 fingerprint, resolved per socket)
# (Earlier UPI-flit / snoops_sent.all version retired: snoops_sent sub-umasks
# read 0 on this stepping and a CHA-issued CXL.cache H2D snoop need not show
# on UPI, so that contrast could not locate the issuer. SF-vs-DIR can.)
# LLC_LOOKUP (event 0x34) needs BOTH a state bit (umask[15:8]) AND a request
# filter (umask_ext, config[47:32]); the perf alias sets only the state, so
# it ANDs with a zero request and counts nothing — verified, and verified
# fixed by reusing the data-read request filter 0x1fc1 (from
# unc_cha_llc_lookup.data_read_all = 0x1fc10000ff34). Our T3 read sweep is
# pure loads, so the data-read filter captures exactly its lookups. State
# bits: SF-{H,E,S} = 0x0e, LLC-{F,M,E,S} = 0xf0. Validated live: a same-
# socket read-sharing workload lights up SF-state on the home socket.
SF_HIT_DRD  = "uncore_cha/config=0x1fc100000e34/"   # found in snoop filter
LLC_HIT_DRD = "uncore_cha/config=0x1fc10000f034/"   # found in LLC data
EVENTS = ",".join([
    SF_HIT_DRD,
    LLC_HIT_DRD,
    "unc_cha_dir_lookup.snp",
    "unc_cha_dir_update.ha",
])
EV_KEYS = ["sf_hit", "llc_hit", "dir_lookup_snp", "dir_update_ha"]
EV_MATCH = {
    "config=0x1fc100000e34": "sf_hit",
    "config=0x1fc10000f034": "llc_hit",
    "unc_cha_dir_lookup.snp": "dir_lookup_snp",
    "unc_cha_dir_update.ha": "dir_update_ha",
}

CASES = [  # (label, binary args, read socket)
    ("idle",        None,                                      None),
    ("base_s1read", ["--corner", "baseline", "--read-cpu", "40"], "S1"),
    ("cxls_s1read", ["--corner", "cxl_s",    "--read-cpu", "40"], "S1"),
    ("cxls_s0read", ["--corner", "cxl_s",    "--read-cpu", "2"],  "S0"),
    ("base_s0read", ["--corner", "baseline", "--read-cpu", "2"],  "S0"),
]


def parse_perf_csv(path):
    """The perf 'runtime' CSV field sums over all 32 CHA boxes, so it is NOT
    the window length — the wrapper wall-clocks the window instead."""
    out = {}
    for raw in pathlib.Path(path).read_text().splitlines():
        f = raw.split(",")
        if len(f) < 5 or not f[0].startswith("S"):
            continue
        key = next((v for k, v in EV_MATCH.items() if k in raw), None)
        if key is None:
            continue
        try:
            n = float(f[2])
        except ValueError:
            continue
        out.setdefault(f[0], {k: 0.0 for k in EV_KEYS})[key] += n
    return out


class GatedPerf:
    """perf stat -a started with events DISABLED (--delay=-1) and toggled
    through a control fd, so only the enable..disable spans are counted.
    `window` accumulates the enabled wall-clock time."""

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
        time.sleep(0.3)                     # counter programming

    def _cmd(self, c):
        self.os.write(self.ctl_w, c + b"\n")
        self.os.read(self.ack_r, 8)        # wait for "ack\n"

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

    if extra is None:                                  # idle
        gp = GatedPerf(perf_out)
        gp.enable(); time.sleep(2.0); gp.disable(); gp.stop()
        return "FIRED lines=0", parse_perf_csv(perf_out), gp.window

    cmd = [str(pathlib.Path(args.bin_dir) / "t3_snoop_source"), args.bdf,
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
        if ready is None:
            raise RuntimeError(f"{tag}: no READY")
        m = re.search(r"node=(\d+) got_node=(-?\d+)", ready)
        if m and m.group(1) != m.group(2):
            print(f"    [WARN] {tag}: buffer landed on node {m.group(2)}, "
                  f"wanted {m.group(1)} — case invalid!")

        gp = GatedPerf(perf_out)
        proc.stdin.write("\n"); proc.stdin.flush()    # start round loop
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
        if fired is None:
            raise RuntimeError(f"{tag}: died in FIRE")
        gp.stop()
        proc.stdin.write("\n"); proc.stdin.flush()
        proc.wait(timeout=120)
    finally:
        if gp is not None and gp.proc.poll() is None:
            gp.proc.kill()
        if proc.poll() is None:
            proc.kill()

    return fired, parse_perf_csv(perf_out), gp.window


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--pages", type=int, default=16)
    ap.add_argument("--rounds", type=int, default=64)
    ap.add_argument("--trials", type=int, default=3)
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default="results")
    args = ap.parse_args()

    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    run_dir = pathlib.Path(args.out_dir) / f"t3_snoop_source_{ts}"
    run_dir.mkdir(parents=True, exist_ok=True)
    print(f"[t3] run dir: {run_dir}  pages={args.pages} "
          f"({args.pages * 64} lines per fire)")

    rows = []
    for t in range(args.trials):
        for label, extra, _ in CASES:
            fired, counts, window = run_case(args, label, extra, run_dir, t)
            m = re.search(r"lines=(\d+)", fired)
            lines = int(m.group(1)) if m else 0
            lat = re.search(r"median_ns=(\d+)", fired)
            med = int(lat.group(1)) if lat else 0
            rows.append((label, t, lines, med, window, counts))
            s0 = counts.get("S0", {}); s1 = counts.get("S1", {})
            print(f"  {label:>12} t{t}: lines={lines:5d} med={med:4d} ns "
                  f"(win {window:4.2f} s) | "
                  f"S0 sfHit={s0.get('sf_hit',0):8.0f} llcHit={s0.get('llc_hit',0):8.0f} "
                  f"dirL={s0.get('dir_lookup_snp',0):8.0f} | "
                  f"S1 sfHit={s1.get('sf_hit',0):8.0f} llcHit={s1.get('llc_hit',0):8.0f} "
                  f"dirL={s1.get('dir_lookup_snp',0):8.0f}")

    # Rate-normalized verdict (background from idle).
    import statistics
    idle = [r for r in rows if r[0] == "idle" and r[4] > 0]
    rates = {}
    for sock in ("S0", "S1"):
        for k in EV_KEYS:
            vals = [r[5].get(sock, {}).get(k, 0) / r[4] for r in idle]
            rates[(sock, k)] = statistics.median(vals) if vals else 0.0

    keys_shown = ("sf_hit", "llc_hit", "dir_lookup_snp")
    print(f"\n[t3] net per line (idle-rate-subtracted), medians over trials:")
    print(f"  {'case':>12} {'med_ns':>7} | " +
          " | ".join(f"{s:>2} {k:>14}" for s in ("S0", "S1") for k in keys_shown))
    for label, _, _ in CASES:
        sel = [r for r in rows if r[0] == label and r[2] > 0]
        if not sel:
            continue
        meds = [statistics.median(
                    (r[5].get(sock, {}).get(k, 0) - rates[(sock, k)] * r[4]) / r[2]
                    for r in sel)
                for sock in ("S0", "S1")
                for k in keys_shown]
        med_ns = statistics.median(r[3] for r in sel)
        print(f"  {label:>12} {med_ns:7.0f} | " +
              " | ".join(f"{v:17.2f}" for v in meds))
    # Paired difference: cxls and base have IDENTICAL read patterns, so the
    # per-trial (cxls - base) cancels the (large, drifting) background and
    # isolates the device effect. Report per socket per event with spread.
    def paired(cxls_lbl, base_lbl, tag):
        cx = {(r[0], r[1]): r for r in rows if r[0] == cxls_lbl}
        bs = {(r[0], r[1]): r for r in rows if r[0] == base_lbl}
        trials = sorted({k[1] for k in cx} & {k[1] for k in bs})
        if not trials:
            return
        print(f"\n  PAIRED Δ ({cxls_lbl} − {base_lbl}), per line, by trial:")
        for sock in ("S0", "S1"):
            for k in ("sf_hit", "llc_hit", "dir_lookup_snp"):
                ds = []
                for tr in trials:
                    rc, rb = cx[(cxls_lbl, tr)], bs[(base_lbl, tr)]
                    if rc[2] == 0 or rb[2] == 0:
                        continue
                    ds.append(rc[5].get(sock, {}).get(k, 0) / rc[2]
                              - rb[5].get(sock, {}).get(k, 0) / rb[2])
                if ds:
                    print(f"    {sock} {k:>14}: mean {statistics.mean(ds):+7.2f}  "
                          f"[{min(ds):+7.2f}, {max(ds):+7.2f}]  ({tag})")
    paired("cxls_s1read", "base_s1read", "454-corner: S1 reads device-S")
    paired("cxls_s0read", "base_s0read", "117-corner: S0 reads device-S")
    print("\n  device tracked in a CHA SF -> +~1 sf_hit on the tracking socket;\n"
          "  in-memory directory only    -> +dir_lookup_snp, sf_hit flat.")


if __name__ == "__main__":
    sys.exit(main())
