#!/usr/bin/env python3
"""sharer_evict_run.py — drive bin/host_s_sharer_evict_probe across the arm
matrix and confirm each survivor's state with per-socket CHA PMON.

Question (see doc/closed_issues/host_s_read_home_asymmetry.md § host-only
F-propagation): when one sharer
of an S line is dropped by a SILENT cache eviction (not clflush), does the
surviving sharer get promoted to E — and does that depend on the two sharers
being same-socket vs cross-socket? H-user says a same-socket snoop filter (SF)
promotes the last local sharer; H-alt says the device's EXPLICIT CleanEvict
notifies the home and that, not same-socket, is what promotes.

Per arm the probe runs --gated; this wrapper brackets each variant's cross-
socket READ sweep (FIRE..FIRED) with `perf stat -a --per-socket` programmed for
the LLC_LOOKUP (0x34) resident-state events. The probe's construction runs
OUTSIDE the FIRE window (PMON disabled), so the counts reflect only the read on
the line's resident state:
    sf_e  -> survivor resident E in the snoop filter   (PROMOTED)
    sf_s  -> survivor resident S in the snoop filter    (still shared)
    llc_e / llc_s -> same split in the LLC data array
The decisive read: on the SURVIVOR's socket, sf_e>>sf_s => survivor became E.

PMON encoding follows t3_snoop_source.py: config = ext(0x1fc1, the DRd request
filter — our sweep is pure loads) << 32 | state_umask << 8 | 0x34. State umasks
(reference_llc_lookup_state_umask): SF_S=0x02 SF_E=0x04 ; LLC_S=0x10 LLC_E=0x20.
Exactly 4 events => 4 general CHA counters => no perf multiplexing.

GOTCHA: if a cha_mon-based tool (cha_monitor / cacheline_state_latency) ran
before, the uncore is left frozen (MSR 0x2ff0) and perf reads 0. Unfreeze first:
    sudo wrmsr -p 0 0x2ff0 0 ; sudo wrmsr -p 32 0x2ff0 0
(--unfreeze does this for you.)

Usage:  sudo python3 python/experiments/host_line_state/sharer_evict_run.py [--build-dir bin]
            [--out-dir log] [--reps 12] [--rounds 16] [--unfreeze] [--dry-run]
"""

import argparse
import datetime
import os
import pathlib
import re
import signal
import subprocess
import sys
import time

# LLC_LOOKUP (0x34) resident-state read-out, DRd request filter 0x1fc1.
EVENTS_CFG = {
    "sf_e":  "uncore_cha/config=0x1fc100000434/",   # SF hit, E
    "sf_s":  "uncore_cha/config=0x1fc100000234/",   # SF hit, S
    "llc_e": "uncore_cha/config=0x1fc100002034/",   # LLC data hit, E
    "llc_s": "uncore_cha/config=0x1fc100001034/",   # LLC data hit, S
}
EV_KEYS = list(EVENTS_CFG)
EVENTS = ",".join(EVENTS_CFG.values())
EV_MATCH = {cfg.split("config=")[1].rstrip("/"): k for k, cfg in EVENTS_CFG.items()}

# (label, build, [probe args]).  survivor socket noted in the comment.
ARMS = [
    # cross-socket (Exp2 territory; reproduced here with the F-vs-S read-out)
    ("xsock_evictF_home0", "host2",  ["--f-cpu", "0",  "--s-cpu", "32", "--evict", "f"]),   # survivor 32 (S1)
    ("xsock_evictF_home1", "host2",  ["--f-cpu", "0",  "--s-cpu", "32", "--evict", "f", "--home-node", "1"]),
    ("xsock_evictS_home0", "host2",  ["--f-cpu", "0",  "--s-cpu", "32", "--evict", "s"]),   # survivor 0 (S0) control
    # same-socket on S1 (the device's socket) — the H-user vs H-alt discriminator
    ("samesockS1_evictF_h0", "host2", ["--f-cpu", "32", "--s-cpu", "33", "--evict", "f"]),  # survivor 33 (S1)
    ("samesockS1_evictF_h1", "host2", ["--f-cpu", "32", "--s-cpu", "33", "--evict", "f", "--home-node", "1"]),
    ("samesockS1_evictS_h0", "host2", ["--f-cpu", "32", "--s-cpu", "33", "--evict", "s"]),  # survivor 32 (S1) control
    # same-socket on S0 — symmetry control
    ("samesockS0_evictF_h0", "host2", ["--f-cpu", "0",  "--s-cpu", "1",  "--evict", "f"]),  # survivor 1 (S0)
    # device explicit CleanEvict (H-alt control)
    ("device_keeperS1_h0", "device", ["--keeper-cpu", "32"]),                               # survivor 32 (S1)
    ("device_keeperS1_h1", "device", ["--keeper-cpu", "32", "--home-node", "1"]),
    ("device_keeperS0_h0", "device", ["--keeper-cpu", "0"]),                                # survivor 0 (S0)
]


def parse_perf_csv(path):
    """Sum each event over all CHA boxes, per socket. perf --per-socket rows look
    like:  S0,<ncpus>,<value>,...,<event>,..."""
    out = {}
    if not pathlib.Path(path).exists():
        return out
    for raw in pathlib.Path(path).read_text().splitlines():
        f = raw.split(",")
        if len(f) < 4 or not f[0].startswith("S"):
            continue
        key = next((v for sub, v in EV_MATCH.items() if sub in raw), None)
        if key is None:
            continue
        try:
            n = float(f[2])
        except ValueError:
            continue
        out.setdefault(f[0], {k: 0.0 for k in EV_KEYS})[key] += n
    return out


class GatedPerf:
    """perf stat -a started with events DISABLED (--delay=-1), toggled through a
    control fd so only enable..disable spans count. One instance per variant."""

    def __init__(self, perf_out):
        self.ctl_r, self.ctl_w = os.pipe()
        self.ack_r, self.ack_w = os.pipe()
        self.enabled = False
        self.proc = subprocess.Popen(
            ["perf", "stat", "-a", "--per-socket", "-x,", "-e", EVENTS,
             "--delay=-1", "--control", f"fd:{self.ctl_r},{self.ack_w}",
             "-o", str(perf_out)],
            pass_fds=(self.ctl_r, self.ack_w))
        time.sleep(0.3)                       # let perf program the counters

    def _cmd(self, c):
        os.write(self.ctl_w, c + b"\n")
        os.read(self.ack_r, 8)                # wait for "ack\n"

    def enable(self):
        if not self.enabled:
            self._cmd(b"enable"); self.enabled = True

    def disable(self):
        if self.enabled:
            self._cmd(b"disable"); self.enabled = False

    def stop(self):
        self.disable()
        self.proc.send_signal(signal.SIGINT)
        try:
            self.proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        for fd in (self.ctl_r, self.ctl_w, self.ack_r, self.ack_w):
            try:
                os.close(fd)
            except OSError:
                pass


def run_arm(args, label, build, extra, run_dir):
    cmd = [str(pathlib.Path(args.build_dir) / "host_s_sharer_evict_probe"),
           "--build", build, "--gated",
           "--reps", str(args.reps), "--rounds", str(args.rounds),
           "--bdf", args.bdf] + extra
    if build == "device":
        cmd += []                              # keeper/home already in extra
    if args.dry_run:
        print("  DRY:", " ".join(cmd))
        return None, {}, ""

    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, bufsize=1)
    counts = {}                                # variant -> {socket -> {event -> n}}
    summary = []
    perf = None
    cur_var = None
    try:
        for line in proc.stdout:
            line = line.rstrip("\n")
            if line.startswith("READY"):
                proc.stdin.write("\n"); proc.stdin.flush()
            elif line.startswith("FIRE "):
                var = line.split()[1]
                if var != cur_var:             # new variant -> fresh perf process
                    if perf is not None:
                        perf.stop(); counts[cur_var] = parse_perf_csv(run_dir / f"perf_{label}_{cur_var}.csv")
                    perf = GatedPerf(run_dir / f"perf_{label}_{var}.csv")
                    cur_var = var
                perf.enable()
                proc.stdin.write("\n"); proc.stdin.flush()
            elif line.startswith("FIRED "):
                if perf is not None:
                    perf.disable()
                proc.stdin.write("\n"); proc.stdin.flush()
            elif line.startswith("DONE"):
                proc.stdin.write("\n"); proc.stdin.flush()
                break
            else:
                summary.append(line)
        if perf is not None:
            perf.stop(); counts[cur_var] = parse_perf_csv(run_dir / f"perf_{label}_{cur_var}.csv")
        proc.wait(timeout=120)
    finally:
        if perf is not None and perf.proc.poll() is None:
            perf.proc.kill()
        if proc.poll() is None:
            proc.kill()
    return summary, counts, "\n".join(summary)


def survivor_socket(extra, build):
    """Which socket the survivor sits on (for reading the decisive sf_e/sf_s)."""
    def node(cpu):
        return 0 if (cpu & 63) < 32 else 1
    if build == "device":
        kc = int(extra[extra.index("--keeper-cpu") + 1]) if "--keeper-cpu" in extra else 32
        return f"S{node(kc)}"
    f = int(extra[extra.index("--f-cpu") + 1]); s = int(extra[extra.index("--s-cpu") + 1])
    evict_f = ("--evict" not in extra) or (extra[extra.index("--evict") + 1] != "s")
    surv = s if evict_f else f
    return f"S{node(surv)}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--build-dir", default="bin")
    ap.add_argument("--out-dir", default="log")
    ap.add_argument("--reps", type=int, default=12)
    ap.add_argument("--rounds", type=int, default=16)
    ap.add_argument("--unfreeze", action="store_true",
                    help="clear uncore freeze (MSR 0x2ff0) on S0/S1 before perf")
    ap.add_argument("--dry-run", action="store_true", help="print commands, run nothing")
    args = ap.parse_args()

    if args.unfreeze and not args.dry_run:
        for cpu in ("0", "32"):
            subprocess.run(["wrmsr", "-p", cpu, "0x2ff0", "0"], check=False)

    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    run_dir = pathlib.Path(args.out_dir) / f"sharer_evict_{ts}"
    if not args.dry_run:
        run_dir.mkdir(parents=True, exist_ok=True)
    print(f"[sharer_evict] run dir: {run_dir}  reps={args.reps} rounds={args.rounds}")

    vre = re.compile(r"TEST\s+write\s+([\d.]+)\s+/\s+read\s+([\d.]+)\s+/\s+local\s+([\d.]+)\s+->\s+(.*)")
    rre = re.compile(r"VERDICT \(refs: E write ([\d.]+) / read ([\d.]+) ; S write ([\d.]+)\)")

    rows = []
    for label, build, extra in ARMS:
        print(f"\n=== arm {label} ({build}) ===")
        summary, counts, raw = run_arm(args, label, build, extra, run_dir)
        if args.dry_run:
            continue
        if not args.dry_run and summary is not None:
            (run_dir / f"out_{label}.txt").write_text(raw)
        vm = next((vre.search(l) for l in summary if vre.search(l)), None)
        rm = next((rre.search(l) for l in summary if rre.search(l)), None)
        tw, tr, tl, verdict = (vm.group(1), vm.group(2), vm.group(3), vm.group(4)) if vm else ("?", "?", "?", "?")
        ssock = survivor_socket(extra, build)
        test_pmon = counts.get("TEST", {}).get(ssock, {})
        print(f"  survivor socket {ssock}  verdict: {verdict}")
        print(f"  TEST timing: write={tw} read={tr} local={tl} ns")
        print(f"  TEST PMON on {ssock}: " +
              "  ".join(f"{k}={test_pmon.get(k, 0):.0f}" for k in EV_KEYS))
        rows.append((label, build, ssock, tw, tr, tl, verdict, counts))

    if args.dry_run:
        return 0

    # CSV summary: timing verdict + per-survivor-socket resident-state PMON.
    csv = run_dir / "summary.csv"
    with open(csv, "w") as fh:
        fh.write("arm,build,survivor_sock,test_write_ns,test_read_ns,test_local_ns,verdict," +
                 ",".join(f"TEST_{k}" for k in EV_KEYS) + "\n")
        for label, build, ssock, tw, tr, tl, verdict, counts in rows:
            tp = counts.get("TEST", {}).get(ssock, {})
            fh.write(f"{label},{build},{ssock},{tw},{tr},{tl},\"{verdict}\"," +
                     ",".join(f"{tp.get(k, 0):.0f}" for k in EV_KEYS) + "\n")
    print(f"\n[sharer_evict] wrote {csv}")
    print("  Read: same-socket TEST verdict=E with sf_e>>sf_s  => H-user (SF promotes last local sharer).")
    print("        same-socket TEST verdict=S (like cross-socket) but device TEST=E => H-alt (explicit CleanEvict).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
