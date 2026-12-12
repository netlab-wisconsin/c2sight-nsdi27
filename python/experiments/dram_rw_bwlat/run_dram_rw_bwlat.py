#!/usr/bin/env python3
"""Drive a `dram_rw_bwlat` campaign: take the rig, run the phases, reduce.

Design spec:    doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md (authority)
Execution plan: doc/specs/2026-08-31-dram-bwlat-path2-path4-plan.zh.md Tasks 5 and 7
Results owner:  doc/opened_issues/dram_rw_bwlat/README.md

WHAT THIS EXPERIMENT IS. `dram_bwlat` plus ONE axis. The y is still added
cold-read latency and the four probe paths, the two IMC relations, the CHA set
and the rate ladder are db_plan's, linked verbatim. The axis this campaign adds
is `traffic_dir` -- what the PRESSURE does to the media, read or write -- and
the `figure` projection of it: path2 is home socket 1 (IntraC, InterD), path4
is home socket 0 (InterC, InterCD). Two figures x two directions = the four
panels path2_read / path2_write / path4_read / path4_write, and each panel has
EXACTLY four lines: two probe paths x {same_imc, different_imc}.

The write panel's y is still a cold READ latency (ds §10 blind spot 1). Nothing
in this file switches the probe's opcode, and there is no flag here that could.

WHAT THIS FILE OWNS. The C probe owns the matrix, the gates and the 107-column
CSV; it runs Phase 1 (the per-controller, per-direction ceilings) and Phase 2
(the ladder) inside ONE invocation, because both need the same pools, the same
pinned probe core and the same pressure pool. What it does NOT own is
everything around the run:

  the rig     The FPGA traffic generator, the CLST monitor and the CHA PMON are
              PROCESS SINGLETONS, and plat_cha_program() rewrites all 64 boxes
              on BOTH sockets -- "I will use another CHA" is not isolation. So
              this script takes a flock on the SHARED rig lock (the same file
              `dram_bwlat` and the gdir campaigns take, so the two twins cannot
              run at once), then waits for a clear window with no other probe in
              `ps`, and only then starts. Names in `ps -eo comm=` are truncated
              to 15 bytes, which is why the pattern below has no full binary
              names in it.
  the MSR     The prefetcher state (0x1a4) is recorded AS FOUND before the run
              and compared after. The probe restores it itself, on atexit and
              on SIGINT/SIGTERM; this is the outside witness that it did. A
              leaked 0x2f is invisible and self-perpetuating -- every later run
              on this box would silently measure a prefetch-disabled machine.
  the BAR     PCIe COMMAND must carry Memory-Space + Bus-Master or every MMIO
              read silently returns nothing. InterD and InterCD are DEVICE
              probes, so this matters in three of the four panels' lines.

PHASES. `--phase 0` is the construction smoke: parked and unpaced only, one
repetition, no ceiling calibration. `--phase 2` is the formal campaign. Run 0
first and read its gates before spending the machine on 2.

WHY `unpaced` IS NOT A FORMAL RUNG. Phase 2's x axis is absolute GB/s, and the
read arm and the write arm must be readable against ONE ladder. An unpaced take
lands wherever that direction's ceiling happens to be, so it is a calibration
measurement (Phase 1), never a plotted point.
"""

import argparse
import os
import re
import shlex
import subprocess
import sys
import time
from datetime import datetime, timezone

# .../python/experiments/dram_rw_bwlat/run_dram_rw_bwlat.py -> the repo root is
# four levels up, not three: dram_rw_bwlat, experiments, python, REPO. One level
# off and every REFUSED message points at a binary that was never there.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
PROBE = os.path.join(REPO, "bin", "dram_rw_bwlat_probe")
LOGDIR = os.path.join(REPO, "log", "dram_rw_bwlat")
# The SHARED rig lock, deliberately NOT log/dram_rw_bwlat/.rig.lock. A private
# lock per experiment would let this campaign and `dram_bwlat` reprogram all 64
# CHA boxes under each other and both would still look admitted.
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")
REDUCER = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                       "reduce_dram_rw_bwlat.py")

# `comm` is 15 bytes, so every name here is truncated to 15. A full binary name
# in this list matches NOTHING and the wait silently becomes a no-op that looks
# like it worked. `dram_rw_bwlat_p` is this probe's own truncation; it is in the
# list so a second copy of THIS campaign is caught too.
RIG_BINS = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|walker_probe"
    r"|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr"
    r"|hitme_s1_batch_|hitme_bwlat_pro|cha_imc_bottlen|imc_pa_map_prob"
    r"|dram_bwlat_prob|dram_rw_bwlat_p)$"
)

BDF = "0000:bd:00.1"

# The two axes this experiment adds. Frozen: ds §3.1 names exactly these two
# figures and exactly these two directions, and the reducer draws one panel per
# pair. A typo caught here costs nothing; the same typo reaching the probe costs
# the rig lock, the tenant wait and the pool build first.
FIGURES = ("path2", "path4")
# ONE VALUE SET, TWO INDEPENDENT AXES (ds rev 2 §2). `probe_dir` is the
# direction of the ONE timed access; `pressure_dir` is the direction of the
# background media traffic. rev 1 had a single `traffic_dir` used for both
# meanings; this file no longer accepts that flag at all, so a script that
# still passes it gets a hard error rather than a silently halved matrix.
DIRS = ("read", "write")
TRAFFIC_DIRS = DIRS          # kept for the selftest's own vocabulary

# Tokens of the WITHDRAWN 2026-08-31 design (ds §11). That campaign had seven
# rows, an HDM arm, a device-pressure arm and a soft x; none of it survives. If
# any of these reaches the probe's argv the run is measuring the retired
# methodology, so the selftest asserts they appear nowhere in the command this
# file builds, and --extra is screened for them before the rig is taken.
# `WOWrInvF` has LEFT this list: since 2026-09-01 it is the device write
# probe's real, captured opcode (ds §2.1). `WrCur` and `--traffic-dirs` join
# it -- the first is a CXL 3.0 opcode this CXL 1.1/2.0 IP cannot emit, the
# second is rev 1's one ambiguous flag.
WITHDRAWN_TOKENS = ("mixed", "LH-HDM", "RH-HDM", "d_hdm_hb", "soft_ops",
                    "WrCur", "--traffic-dirs", "--rows", "--imc-placement")

PHASE_ARGS = {
    # Phase 0 runs the BASE pass only: it exists to prove the construction, and
    # a queue table carries no CAS and therefore no placement evidence.
    0: ["--rates", "parked,unpaced", "--reps", "1", "--no-calib",
        "--passes", "base"],
    # Phase 2 runs all four physical passes per logical cell, back to back, so
    # G_PMON_PASS_MATCH compares one measurement rather than how much the
    # machine drifted between them. `deep` runs only on its pre-registered
    # rungs (ds §5.2) -- parked, mid, and near-ceiling-but-still-admitted.
    2: ["--rates", "parked,0.10,0.25,0.50,0.70,0.85,0.95", "--reps", "3",
        "--calib-reps", "3",
        "--passes", "base,queue_read,queue_write,deep",
        "--deep-rungs", "parked,0.50,0.85"],
}

# The frozen construction. Every one of these was set by a measurement on the
# predecessor and is carried over unchanged, because this experiment is the same
# instrument with one more axis -- changing a knob here would make the two
# campaigns' numbers incomparable. The flag NAMES differ from `dram_bwlat`'s
# (--probe-paths / --imc-rels, not --paths / --rels): the probe links db_plan
# but has its own CLI.
COMMON = [
    "--probe-paths", "IntraC,InterC,InterD,InterCD",
    "--imc-rels", "same,diff",
    "--arena-mib", "1024",     # 1 GiB/socket: the device rows need the pressure
                               # pool to outlast the probe (run-1 finding)
    "--samples", "256",
    "--hops", "16",
    "--dev-samples", "128",
    "--press-group", "32",     # the pacing token; a different group size moves
                               # the achieved rate, not just its granularity
    # THE HOST WRITE PROBE'S SLICE IS SMALL AND FROZEN. Every line has to still
    # hold its dirty private copy when the timed CLFLUSH reaches it; the longer
    # the slice, the more of it the pressure back-invalidates first, and a flush
    # of an already-evicted line measures nothing (ds §2.2.3).
    "--wprobe-lines", "256",
]


def build_cmd(phase, figures, pdirs, sdirs, bdf, out, label, extra=(),
              opcode_observed=None):
    """The exact probe command line. Pure: the selftest inspects this.

    @opcode_observed is the Phase-0 capture's answer, passed through verbatim
    (`hostread=..,devwrite=..`). It is NOT defaulted: an opcode nobody watched
    go out on the wire must leave probe_opcode_observed EMPTY so
    G_PROBE_OPCODE fails, rather than being handed the requested name and
    comparing it with itself.
    """
    cmd = [PROBE] + COMMON + [
        "--figures", figures,
        "--probe-dirs", pdirs,
        "--pressure-dirs", sdirs,
    ] + PHASE_ARGS[phase] + [
        "--bdf", bdf, "--out-dir", out,
        "--label", label or (f"dram_rw_bwlat {figures} probe {pdirs} "
                             f"pressure {sdirs} phase {phase}"),
    ]
    if opcode_observed:
        cmd += ["--opcode-observed", opcode_observed]
    return cmd + list(extra)


def check_axis(value, allowed, flag):
    """Split a comma list, refuse anything not in the frozen set. Returns the
    normalised string, or raises ValueError naming the bad token."""
    toks = [t.strip() for t in value.split(",") if t.strip()]
    if not toks:
        raise ValueError(f"{flag} is empty")
    for t in toks:
        if t not in allowed:
            raise ValueError(f"{flag} token {t!r} is not one of "
                             f"{','.join(allowed)}")
    if len(set(toks)) != len(toks):
        raise ValueError(f"{flag} repeats a token: {value!r}")
    return ",".join(toks)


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

    # ---- the tenant pattern ------------------------------------------------
    # It must match TRUNCATED names and nothing else. A full name here matches
    # nothing, and the wait silently becomes a no-op.
    alts = RIG_BINS.pattern.replace("^(", "").replace(")$", "").split("|")
    check(all(len(p) <= 15 for p in alts),
          "every alternative fits in comm's 15 bytes: "
          f"{[p for p in alts if len(p) > 15]}")
    for name in ("dram_rw_bwlat_p", "dram_bwlat_prob", "hitme_s1_batch_",
                 "home_interf_pro", "cha_imc_bottlen", "bw_run"):
        check(RIG_BINS.match(name), f"{name} is recognised as a rig tenant")
    for name in ("dram_rw_bwlat_probe", "dram_bwlat_probe",
                 "hitme_s1_batch_probe", "bash", "python3", "claude", ""):
        check(not RIG_BINS.match(name), f"{name} is NOT matched")
    # This campaign's own probe must be in the list, or two copies of it could
    # program the CHA boxes against each other.
    check("dram_rw_bwlat_p" in alts, "this probe guards against itself")

    # ---- the phases --------------------------------------------------------
    check(set(PHASE_ARGS) == {0, 2}, "two phases are defined")
    check("--no-calib" in PHASE_ARGS[0],
          "phase 0 skips the ceiling calibration")
    check("--no-calib" not in PHASE_ARGS[2],
          "phase 2 measures the ceilings it bins against")
    check(PHASE_ARGS[2][PHASE_ARGS[2].index("--reps") + 1] == "3",
          "the formal campaign runs the ds's 3 repetitions")
    r2 = PHASE_ARGS[2][PHASE_ARGS[2].index("--rates") + 1]
    check("parked" in r2, "rate level 0 is parked")
    check("unpaced" not in r2,
          "unpaced is NOT a formal rung: it is the ceiling measurement, and "
          "the read and write arms must share one absolute x ladder")
    check("unpaced" in PHASE_ARGS[0][PHASE_ARGS[0].index("--rates") + 1],
          "phase 0 does take the unpaced smoke point")

    # ---- the four physical passes (ds §5.2) --------------------------------
    p2 = PHASE_ARGS[2]
    passes = p2[p2.index("--passes") + 1].split(",")
    check(passes == ["base", "queue_read", "queue_write", "deep"],
          f"phase 2 runs all four passes, got {passes}")
    check("base" in passes,
          "without `base` there is no CAS, so no x axis and nothing for the "
          "queue passes' anchors to be matched against")
    check(PHASE_ARGS[0][PHASE_ARGS[0].index("--passes") + 1] == "base",
          "phase 0 proves the construction, and only `base` carries the "
          "placement evidence")
    deep = p2[p2.index("--deep-rungs") + 1].split(",")
    check("parked" in deep and len(deep) >= 3,
          f"the deep pass covers parked, a mid rung and a near-ceiling one: "
          f"{deep}")
    rungs = p2[p2.index("--rates") + 1].split(",")
    for d in deep:
        check(d in rungs, f"deep rung {d!r} is not one of the formal rungs")

    # ---- the host write probe's frozen slice -------------------------------
    check(COMMON[COMMON.index("--wprobe-lines") + 1] == "256",
          "the host write probe's slice size is frozen for the campaign")

    # ---- the frozen construction ------------------------------------------
    check(COMMON[COMMON.index("--press-group") + 1] == "32",
          "the pacing token is frozen at 32 lines")
    check("--imc-rels" in COMMON
          and COMMON[COMMON.index("--imc-rels") + 1] == "same,diff",
          "both IMC relations are swept (same/diff is the line-style axis)")
    check("--probe-paths" in COMMON
          and COMMON[COMMON.index("--probe-paths") + 1]
              == "IntraC,InterC,InterD,InterCD",
          "all four probe paths are offered; the probe drops the ones whose "
          "figure was not selected")

    # ---- the three axes ----------------------------------------------------
    check(check_axis("path2,path4", FIGURES, "--figures") == "path2,path4",
          "both figures parse")
    check(check_axis("read,write", DIRS, "--probe-dirs") == "read,write",
          "both probe directions parse")
    check(check_axis("read,write", DIRS, "--pressure-dirs") == "read,write",
          "both pressure directions parse")
    for bad, allowed, flag in (("path3", FIGURES, "--figures"),
                               ("mixed", DIRS, "--probe-dirs"),
                               ("mixed", DIRS, "--pressure-dirs"),
                               ("", FIGURES, "--figures"),
                               ("read,read", DIRS, "--probe-dirs")):
        try:
            check_axis(bad, allowed, flag)
            check(False, f"{flag} {bad!r} should have been refused")
        except ValueError:
            pass

    # ---- the withdrawn design cannot reach the probe ------------------------
    # Its tokens must not appear in ANY argv this file builds, in either phase.
    for phase in (0, 2):
        cmd = build_cmd(phase, "path2,path4", "read,write", "read,write", BDF,
                        os.path.join(LOGDIR, "selftest"), "")
        joined = shlex.join(cmd)
        for bad in WITHDRAWN_TOKENS:
            check(bad not in joined,
                  f"withdrawn-design token {bad!r} appears in phase {phase}: "
                  f"{joined}")
        # The printed line must be paste-able as-is: the label has spaces.
        check(shlex.split(joined) == cmd,
              f"phase {phase}'s printed command round-trips through the shell")
        # And the identity of the command itself.
        check(cmd[0] == PROBE, f"phase {phase} runs {PROBE}")
        check("--figures" in cmd and "--probe-dirs" in cmd
              and "--pressure-dirs" in cmd,
              f"phase {phase} carries all three axes")
        check("--traffic-dirs" not in cmd,
              f"phase {phase} must not use rev 1's ambiguous flag")
        check("--passes" in cmd, f"phase {phase} names its PMON passes")
        # An opcode nobody captured stays EMPTY: no default is passed.
        check("--opcode-observed" not in cmd,
              f"phase {phase} must not invent an observed opcode")
        check(cmd.count("--rates") == 1 and cmd.count("--out-dir") == 1,
              f"phase {phase} sets each flag once")

    # ---- ids and paths -----------------------------------------------------
    rid = run_id(2, "x")
    check(rid.startswith("formal_") and rid.endswith("_x"), f"run id {rid}")
    check(run_id(0, "").startswith("phase0_"), "phase 0 run id")

    # The repo root must actually be the repo, and the rig lock must be the
    # SHARED one -- a private lock here would let the twin campaigns overlap.
    check(os.path.isdir(os.path.join(REPO, "src", "experiments",
                                     "dram_rw_bwlat")),
          f"REPO resolves to the repo root, got {REPO}")
    check(os.path.isfile(os.path.join(REPO, "Makefile")), "REPO has the Makefile")
    check(RIGLOCK == os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock"),
          f"the rig lock is the shared one, got {RIGLOCK}")
    check(os.path.basename(PROBE) == "dram_rw_bwlat_probe",
          f"the probe is this experiment's, got {PROBE}")
    check(LOGDIR == os.path.join(REPO, "log", "dram_rw_bwlat"),
          f"output goes under log/, got {LOGDIR}")

    print("selftest: ok" if not fails else f"selftest: {fails} FAILURE(S)")
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--phase", type=int, choices=(0, 2), default=0)
    ap.add_argument("--figures", default="path2,path4",
                    help="path2 (home s1: IntraC,InterD) and/or path4 "
                         "(home s0: InterC,InterCD)")
    ap.add_argument("--probe-dirs", default="read,write",
                    help="what the ONE TIMED access does: read (a cold read) "
                         "or write (a host CLFLUSH writeback / a device "
                         "WOWrInvF + barrier)")
    ap.add_argument("--pressure-dirs", default="read,write",
                    help="what the BACKGROUND traffic does to the media; this "
                         "is what the x axis measures")
    ap.add_argument("--opcode-observed", default="",
                    help="the Phase-0 capture's answer, e.g. "
                         "devwrite=WOWrInvF,devread=RdCurr. Left empty, "
                         "G_PROBE_OPCODE fails every cell -- an opcode nobody "
                         "captured may not be named in a figure")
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

    try:
        figures = check_axis(a.figures, FIGURES, "--figures")
        pdirs = check_axis(a.probe_dirs, DIRS, "--probe-dirs")
        sdirs = check_axis(a.pressure_dirs, DIRS, "--pressure-dirs")
    except ValueError as e:
        print(f"REFUSED: {e}", file=sys.stderr)
        return 1

    # A leftover flag from the withdrawn design would be refused by plat_cli
    # anyway -- but only AFTER this script has taken the rig lock and waited out
    # every tenant. Refuse it here, while that costs nothing.
    for bad in WITHDRAWN_TOKENS:
        if any(bad in x for x in a.extra):
            print(f"REFUSED: --extra carries {bad!r}, a token of the withdrawn "
                  f"2026-08-31 design (ds §11). This campaign has no HDM arm, "
                  f"no device pressure, no mixed row and no soft x.",
                  file=sys.stderr)
            return 1

    if not os.path.exists(PROBE):
        print(f"REFUSED: {PROBE} is not built (make dram_rw_bwlat_probe)",
              file=sys.stderr)
        return 1

    rid = run_id(a.phase, a.label)
    out = os.path.join(LOGDIR, rid)
    cmd = build_cmd(a.phase, figures, pdirs, sdirs, a.bdf, out, a.label,
                    a.extra, a.opcode_observed)

    npanel = (len(figures.split(",")) * len(pdirs.split(","))
              * len(sdirs.split(",")))
    print(f"[plan] {npanel} panel(s): "
          + " ".join(f"{f}_probe_{p}_pressure_{s}"
                     for f in figures.split(",")
                     for p in pdirs.split(",")
                     for s in sdirs.split(","))
          + " -- 4 lines each (2 probe paths x same/diff)")
    if not a.opcode_observed:
        print("[note] no --opcode-observed: G_PROBE_OPCODE will fail every "
              "cell until the Phase-0 capture fills it. That is intended for "
              "a construction smoke and WRONG for a formal run.")

    if a.dry_run:
        # shlex.join, not " ".join: the default --label has spaces in it, and an
        # unquoted line pasted into a root shell makes the probe treat
        # "read,write" as a positional argument and answer with a usage dump.
        print(shlex.join(cmd))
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
    lock.write(f"{os.getpid()} dram_rw_bwlat "
               f"{datetime.now(timezone.utc).isoformat()}\n")
    lock.flush()
    print(f"[rig] lock acquired (pid {os.getpid()})")
    wait_clear(a.clear_s)

    before = msr_1a4()
    print(f"[msr] 0x1a4 as-found: {before}")
    print(f"[bar] COMMAND -> {enable_bar(a.bdf)}")

    print("[run] " + shlex.join(cmd))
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
        # Say it plainly when the reducer is absent: a bare python traceback
        # here reads like the RUN failed, and the run is the expensive part.
        if os.path.isfile(REDUCER):
            subprocess.run([sys.executable, REDUCER, "--run", out], check=False)
        else:
            print(f"[reduce] {REDUCER} is not present -- raw CSV only",
                  file=sys.stderr)

    # Hand the run back to the invoking user: the probe runs as root and its
    # artifacts would otherwise be unreadable to the analysis that follows.
    owner = os.environ.get("SUDO_UID")
    if owner and os.path.isdir(out):
        gid = int(os.environ.get("SUDO_GID", owner))
        for root, dirs_, files in os.walk(out):
            for n in dirs_ + files:
                try:
                    os.chown(os.path.join(root, n), int(owner), gid)
                except OSError:
                    pass
        try:
            os.chown(out, int(owner), gid)
        except OSError:
            pass

    print(f"[run] artifacts in {out}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
