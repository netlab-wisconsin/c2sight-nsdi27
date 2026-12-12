#!/usr/bin/env python3
"""Drive a `dram_bwlat` campaign: take the rig, run the phases, reduce.

Design spec:    doc/specs/2026-08-28-dram-bwlat-ds.zh.md (methodology authority)
Execution plan: doc/specs/2026-08-28-dram-bwlat-plan.zh.md Tasks 7 and 9
Results owner:  doc/opened_issues/dram_bwlat/README.md

WHAT THIS FILE OWNS. The C probe owns the matrix, the gates and the CSV; it
runs Phase 1 (the per-controller ceilings) and Phase 2 (the ladder) inside one
invocation, because both need the same pools, the same pinned probe core and
the same pressure pool. What it does NOT own is everything around the run:

  the rig     The FPGA traffic generator, the CLST monitor and the CHA PMON are
              PROCESS SINGLETONS, and plat_cha_program() rewrites all 64 boxes
              on BOTH sockets -- "I will use another CHA" is not isolation. So
              this script takes a flock on the shared rig lock, then waits for
              a clear window with no other probe in `ps`, and only then starts.
              Names in `ps -eo comm=` are truncated to 15 bytes, which is why
              the pattern below has no full binary names in it.
  the MSR     The prefetcher state (0x1a4) is recorded AS FOUND before the run
              and compared after. The probe restores it itself, on atexit and
              on SIGINT/SIGTERM; this is the outside witness that it did.
  the BAR     PCIe COMMAND must carry Memory-Space + Bus-Master or every MMIO
              read silently returns nothing.

PHASES. `--phase 0` is the construction smoke: parked and unpaced only, one
repetition, no ceiling calibration. `--phase 2` is the formal campaign. Run 0
first and read its gates before spending the machine on 2.
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
from datetime import datetime, timezone

# .../python/experiments/dram_bwlat/run_dram_bwlat.py -> the repo root is four
# levels up, not three: dram_bwlat, experiments, python, REPO.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
PROBE = os.path.join(REPO, "bin", "dram_bwlat_probe")
LOGDIR = os.path.join(REPO, "log", "dram_bwlat")
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")

# `comm` is 15 bytes, so every name here is truncated to 15. A full binary name
# in this list matches NOTHING and the wait becomes a no-op that looks like it
# worked.
RIG_BINS = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|walker_probe"
    r"|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr"
    r"|hitme_s1_batch_|hitme_bwlat_pro|cha_imc_bottlen|imc_pa_map_prob"
    r"|dram_bwlat_prob)$"
)

BDF = "0000:bd:00.1"

PHASE_ARGS = {
    0: ["--rates", "parked,unpaced", "--reps", "1", "--no-calib"],
    2: ["--rates", "parked,0.10,0.25,0.50,0.70,0.85,0.95", "--reps", "3",
        "--calib-reps", "3"],
}

# The frozen construction. Every one of these was set by a measurement, and the
# reason is on the probe's own --help line.
COMMON = [
    "--paths", "IntraC,InterC,InterD,InterCD",
    "--rels", "same,diff",
    "--arena-mib", "1024",
    "--samples", "256",
    "--hops", "16",
    "--dev-samples", "128",
    "--press-group", "32",
]


def tenants():
    """Every process whose truncated comm is a known rig binary."""
    out = subprocess.run(["ps", "-eo", "pid=,comm="], capture_output=True,
                         text=True).stdout
    hits = []
    for line in out.splitlines():
        parts = line.split(None, 1)
        if len(parts) == 2 and RIG_BINS.match(parts[1].strip()):
            hits.append(line.strip())
    return hits


def wait_clear(clear_s, poll_s=5.0, verbose=True):
    """Wait until no rig binary has been seen for @clear_s seconds."""
    clear = 0.0
    waited = 0.0
    while True:
        t = tenants()
        if t:
            if verbose and clear > 0:
                print(f"[rig] busy again after {clear:.0f}s clear: {t}")
            clear = 0.0
        else:
            clear += poll_s
            if clear >= clear_s:
                if verbose:
                    print(f"[rig] clear for {clear:.0f}s -- taking it")
                return
        time.sleep(poll_s)
        waited += poll_s
        if verbose and waited % 300 == 0:
            print(f"[rig] still waiting, {waited:.0f}s")


def msr_1a4():
    try:
        out = subprocess.run(["rdmsr", "-a", "0x1a4"], capture_output=True,
                             text=True).stdout
        return sorted(set(x.strip() for x in out.split() if x.strip()))
    except FileNotFoundError:
        return []


def enable_bar(bdf):
    subprocess.run(["setpci", "-s", bdf, "COMMAND=0x006"], check=False)
    out = subprocess.run(["setpci", "-s", bdf, "COMMAND"], capture_output=True,
                         text=True).stdout.strip()
    return out


def run_id(phase, label):
    stamp = datetime.now(timezone.utc).strftime("%Y%m%d_%H%M%S")
    tag = "phase0" if phase == 0 else "formal"
    return f"{tag}_{stamp}" + (f"_{label}" if label else "")


def selftest():
    fails = 0

    def check(c, m):
        nonlocal fails
        if not c:
            fails += 1
            print(f"  FAIL {m}")

    # The tenant pattern must match TRUNCATED names and nothing else. A full
    # name here matches nothing, and the wait silently becomes a no-op.
    for name in ("hitme_s1_batch_", "home_interf_pro", "dram_bwlat_prob",
                 "cha_imc_bottlen", "bw_run"):
        check(RIG_BINS.match(name), f"{name} is recognised as a rig tenant")
    for name in ("hitme_s1_batch_probe", "dram_bwlat_probe", "bash", "python3",
                 "claude", ""):
        check(not RIG_BINS.match(name), f"{name} is NOT matched")
    check(all(len(p) <= 15 for p in RIG_BINS.pattern
              .replace("^(", "").replace(")$", "").split("|")),
          "every alternative fits in comm's 15 bytes")

    check(set(PHASE_ARGS) == {0, 2}, "two phases are defined")
    check("--no-calib" in PHASE_ARGS[0],
          "phase 0 skips the ceiling calibration")
    check("--no-calib" not in PHASE_ARGS[2],
          "phase 2 measures the ceilings it bins against")
    check(PHASE_ARGS[2][PHASE_ARGS[2].index("--reps") + 1] == "3",
          "the formal campaign runs the ds's 3 repetitions")
    check("parked" in PHASE_ARGS[2][PHASE_ARGS[2].index("--rates") + 1],
          "rate level 0 is parked")
    check("unpaced" not in PHASE_ARGS[2][PHASE_ARGS[2].index("--rates") + 1],
          "unpaced is NOT a formal rung: it is the ceiling measurement, and "
          "the two arms must share one absolute x ladder")
    check(COMMON[COMMON.index("--press-group") + 1] == "32",
          "the pacing token is frozen at 32 lines")
    check("--rels" in COMMON and COMMON[COMMON.index("--rels") + 1] == "same,diff",
          "both IMC relations are swept")
    for bad in ("SS", "SD", "DS", "DD"):
        check(bad not in " ".join(COMMON),
              f"{bad} is the sibling experiment's token and must not appear")

    rid = run_id(2, "x")
    check(rid.startswith("formal_") and rid.endswith("_x"), f"run id {rid}")
    check(run_id(0, "").startswith("phase0_"), "phase 0 run id")

    # The repo root must actually be the repo: a path that is one level off
    # makes every REFUSED message point at a binary that was never there.
    check(os.path.isdir(os.path.join(REPO, "src", "experiments", "dram_bwlat")),
          f"REPO resolves to the repo root, got {REPO}")
    check(os.path.isfile(os.path.join(REPO, "Makefile")), "REPO has the Makefile")

    print("selftest: ok" if not fails else f"selftest: {fails} FAILURE(S)")
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--phase", type=int, choices=(0, 2), default=0)
    ap.add_argument("--label", default="")
    ap.add_argument("--bdf", default=BDF)
    ap.add_argument("--clear-s", type=float, default=60.0,
                    help="seconds with no rig tenant before starting")
    ap.add_argument("--extra", nargs=argparse.REMAINDER, default=[],
                    help="everything after this is passed to the probe verbatim")
    ap.add_argument("--no-reduce", action="store_true")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the command and exit; touches nothing")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()

    if not os.path.exists(PROBE):
        print(f"REFUSED: {PROBE} is not built (make dram_bwlat_probe)",
              file=sys.stderr)
        return 1

    rid = run_id(a.phase, a.label)
    out = os.path.join(LOGDIR, rid)
    cmd = [PROBE] + COMMON + PHASE_ARGS[a.phase] + [
        "--bdf", a.bdf, "--out-dir", out,
        "--label", a.label or f"dram_bwlat phase {a.phase}",
    ] + list(a.extra)

    if a.dry_run:
        print(" ".join(cmd))
        return 0

    if os.geteuid() != 0:
        print("REFUSED: needs root (MMIO via sysfs, /dev/cpu/*/msr, pagemap, "
              "mlock). Re-run under sudo.", file=sys.stderr)
        return 1

    os.makedirs(LOGDIR, exist_ok=True)
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)

    import fcntl
    lock = open(RIGLOCK, "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        print(f"[rig] another run holds {RIGLOCK} -- waiting")
        fcntl.flock(lock, fcntl.LOCK_EX)
    lock.write(f"{os.getpid()} dram_bwlat {datetime.now(timezone.utc).isoformat()}\n")
    lock.flush()
    print(f"[rig] lock acquired (pid {os.getpid()})")
    wait_clear(a.clear_s)

    before = msr_1a4()
    print(f"[msr] 0x1a4 as-found: {before}")
    print(f"[bar] COMMAND -> {enable_bar(a.bdf)}")

    print("[run] " + " ".join(cmd))
    t0 = time.time()
    rc = subprocess.run(cmd).returncode
    print(f"[run] exit {rc} after {time.time() - t0:.1f}s")

    after = msr_1a4()
    if after != before:
        print(f"WARNING: MSR 0x1a4 is {after}, was {before}. A leaked 0x2f is "
              f"invisible and self-perpetuating -- restore it by hand: "
              f"wrmsr -a 0x1a4 {before[0] if before else '0x20'}",
              file=sys.stderr)
    else:
        print(f"[msr] 0x1a4 restored: {after}")

    if rc == 0 and not a.no_reduce:
        red = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           "reduce_dram_bwlat.py")
        subprocess.run([sys.executable, red, "--run", out], check=False)

    # Hand the run back to the invoking user: the probe runs as root and its
    # artifacts would otherwise be unreadable to the analysis that follows.
    owner = os.environ.get("SUDO_UID")
    if owner and os.path.isdir(out):
        gid = int(os.environ.get("SUDO_GID", owner))
        for root, dirs, files in os.walk(out):
            for n in dirs + files:
                try:
                    os.chown(os.path.join(root, n), int(owner), gid)
                except OSError:
                    pass
        try:
            os.chown(out, int(owner), gid)
        except OSError:
            pass

    print(f"[run] artifacts in {out}")
    if shutil.which("git"):
        pass
    return rc


if __name__ == "__main__":
    sys.exit(main())
