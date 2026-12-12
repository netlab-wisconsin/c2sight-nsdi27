#!/usr/bin/env python3
"""bw_contention - co-run a victim and an antagonist, report BOTH deltas.

File:        python/bandwidth/bw_contention.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Harness gap G4 of doc/specs/2026-08-08-bw-targeted-pressure-replan.md, and
    the vehicle for corner group G5 (contention).

    WHY THIS EXISTS.  Some resources the device simply cannot saturate on its
    own.  The TGEN probe tops out at 25.6 GB/s while aggregate iMC is
    125.5 GiB/s, UPI is >= 97.6 GiB/s and the CXL link is 64 GB/s raw - so a
    solo device stream can never answer "does device traffic crowd the host
    out of the memory system".  Only a co-run can, and only if both actors are
    measured solo first.

    WHY FOUR ARMS PER PAIR, NOT THREE.  The naive design runs the antagonist in
    the background for the whole experiment and measures only the victim.  That
    gives one clean delta and one useless one: the antagonist's own reported
    rate is diluted over its warm-up, the overlap, and its tail, so it answers
    nothing.  The replan asks for BOTH deltas, so each pair is measured twice
    with the roles of "long background process" and "short measured process"
    swapped:

        victim solo | antagonist solo | victim WITH antagonist | antagonist WITH victim

    Both co-run numbers are then short measurements taken entirely inside the
    other actor's steady state, which is the only way they are comparable to
    their own solo runs.

    WHY THE BACKGROUND PROCESS IS NEVER KILLED.  A device-actor bw_run killed
    mid-task leaves the TGEN FSM holding an un-acked task, which is one of the
    two documented ways to wedge this device (CLAUDE.md "Gotchas").  So the
    background run is SIZED to outlive the foreground one and then waited for.
    Killing is a last resort after a generous grace period, and it is recorded.

    WHY OVERLAP IS REPORTED, NOT ASSUMED.  A host actor's duration is exact
    (--duration-ms); a device actor's is loops x lines / rate, which is only
    predictable within about 2x.  So the wrapper timestamps every process and
    reports what fraction of the measured window was actually covered by the
    other actor.  A co-run cell with overlap < 1.0 is not silently averaged in
    - it is flagged, because a partially-overlapped co-run understates the
    interference by exactly the uncovered fraction.

    ONE DEVICE ACTOR PER ARM.  Two processes cannot drive the single TGEN task
    FSM; interleaved register writes corrupt both and can wedge the device.
    Every pair below therefore has at most one device actor, and the wrapper
    refuses any configuration that breaks that rule.  The host side of a pair
    uses --setup none so it never opens the BAR at all.

Usage:
    sudo python3 python/bandwidth/bw_contention.py [--bdf BDF] [--out-dir DIR]
        [--pairs C1,C2] [--reps N] [--dry-run]
    python3 python/bandwidth/bw_contention.py --selftest    # no root, no hw
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import shlex
import signal
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bw_sweep import (  # noqa: E402
    DEFAULT_BDF, _kill_group, enable_bar, parse_bw_csv, preflight_exclusive,
    reserve_hugepages, sanitize, utc_now_iso,
)

MiB = 1024 * 1024

# Seconds of antagonist run-up before the measured process starts.  The host
# streaming workers pin and then frequency-ramp, and the PCU only grants the
# top P-state after seconds of sustained load, so a shorter warm-up would
# measure the antagonist's ramp rather than its steady state.
WARMUP_S = 7.0
# How long to wait for a background run to end ON ITS OWN after the foreground
# one is done.  Generous on purpose: see "never killed" above.
BG_GRACE_S = 180.0
CELL_TIMEOUT_S = 600


# ---------------------------------------------------------------------------
# Actor specs
# ---------------------------------------------------------------------------

def dev(hint, ws, loops, dirn="rd", setup="cold", target="dram:1", extra=()):
    """A device actor.  loops sets its duration; see FG/BG sizing below."""
    return {
        "kind": "device",
        "flags": ["--actor", "device", "--dir", dirn, "--hint", hint,
                  "--setup", setup, "--target", target,
                  "--ws-bytes", str(ws), "--hp", "2M",
                  "--loops", str(loops), "--max-times", "262144",
                  "--chain", "queued"] + list(extra),
    }


def host(ws, ms, threads=8, socket=1, dirn="rd", target="dram:1", extra=()):
    """A host actor.  ALWAYS --setup none: it must not open the BAR, or it
    would collide with the device actor it is co-running against."""
    return {
        "kind": "host",
        "flags": ["--actor", "host", "--dir", dirn, "--target", target,
                  "--setup", "none", "--ws-bytes", str(ws), "--hp", "2M",
                  "--threads", str(threads), "--duration-ms", str(ms),
                  "--op-socket", str(socket)] + list(extra),
    }


# Foreground (measured) windows are short; background runs must outlive
# WARMUP_S + FG so the whole measured window sits inside the other actor's
# steady state.
FG_MS, BG_MS = 2000, 40000

# Device loop counts are NOT a single constant, because a device cell's
# duration depends on the hint: the two rulers differ by 3.1x.  With a 32 MiB
# set (524288 lines per loop):
#     nc            ~397 Mops/s -> 1.32 ms per loop
#     shared/owned  ~127 Mops/s -> 4.13 ms per loop
# so one shared background loop buys three times the wall time an nc one does.
# Sizing both from one number would leave the nc background ending BEFORE the
# measured window closed, silently turning a co-run into a partial one.
# Targets: ~2 s foreground, ~35 s background (covers WARMUP_S + FG with margin).
FG_LOOPS_NC,     BG_LOOPS_NC     = 1515, 26500
FG_LOOPS_ALLOC,  BG_LOOPS_ALLOC  = 484,  8475

PAIRS = {
    # C1 - is device traffic "fair" at the memory controller?  The nc stream is
    # the ideal memory antagonist: 1.002 CAS/op (every op reaches DRAM) with
    # ZERO LLC footprint, so it pressures the iMC and nothing else.
    "C1": {
        "question": "does a device nc stream crowd host threads at the iMC?",
        "victim":    {"name": "host_stream_s1", "fg": host(256 * MiB, FG_MS),
                      "bg": host(256 * MiB, BG_MS)},
        "antagonist": {"name": "dev_nc_cold",
                       "fg": dev("nc", 32 * MiB, FG_LOOPS_NC),
                       "bg": dev("nc", 32 * MiB, BG_LOOPS_NC)},
    },
    # C1b - same victim, but the antagonist is `shared`, which adds roughly one
    # extra DRAM write CAS per op (directory write amplification).  Same offered
    # op rate, more memory-controller work: the amplification is the variable.
    "C1b": {
        "question": "does directory write amplification add iMC pressure?",
        "victim":    {"name": "host_stream_s1", "fg": host(256 * MiB, FG_MS),
                      "bg": host(256 * MiB, BG_MS)},
        "antagonist": {"name": "dev_shared_cold",
                       "fg": dev("shared", 32 * MiB, FG_LOOPS_ALLOC),
                       "bg": dev("shared", 32 * MiB, BG_LOOPS_ALLOC)},
    },
    # C2 - THE GOAL-3 HEADLINE.  RD_OWNED installs the line in the host LLC on
    # its miss path, so a 32 MiB owned stream is a pure LLC polluter.  The
    # victim is sized to live in the LLC (60 MiB total, so ~30 MiB is
    # comfortably resident with room for the polluter to actually contend).
    # If device caching costs host residency, it shows here.
    "C2": {
        "question": "does device RD_OWNED steal host LLC residency?",
        "victim":    {"name": "host_llc_resident",
                      "fg": host(30 * MiB, FG_MS),
                      "bg": host(30 * MiB, BG_MS)},
        "antagonist": {"name": "dev_owned_llc_polluter",
                       "fg": dev("owned", 32 * MiB, FG_LOOPS_ALLOC),
                       "bg": dev("owned", 32 * MiB, BG_LOOPS_ALLOC)},
    },
    # C3 - UPI contention.  The device streams a remote-homed (socket 0) line
    # set, so every op crosses UPI; the host victim runs on socket 0 reading
    # socket 1 memory, crossing UPI the other way.
    "C3": {
        "question": "do device remote-home reads and host cross-UPI reads contend?",
        "victim":    {"name": "host_s0_reads_s1",
                      "fg": host(256 * MiB, FG_MS, socket=0),
                      "bg": host(256 * MiB, BG_MS, socket=0)},
        "antagonist": {"name": "dev_nc_remote_home",
                       "fg": dev("nc", 32 * MiB, FG_LOOPS_NC, target="dram:0"),
                       "bg": dev("nc", 32 * MiB, BG_LOOPS_NC, target="dram:0")},
    },
    # C4 - the reverse direction.  Here the HOST is the antagonist (an
    # iMC-saturating 8-thread stream) and the DEVICE is the victim, to ask
    # whether host pressure can move the 127 Mops/s DCOH allocation clamp.  If
    # the clamp is device-internal it should not move at all, which is itself
    # the result.
    "C4": {
        "question": "does host memory pressure move the DCOH allocation clamp?",
        "victim":    {"name": "dev_shared_clamp",
                      "fg": dev("shared", 32 * MiB, FG_LOOPS_ALLOC),
                      "bg": dev("shared", 32 * MiB, BG_LOOPS_ALLOC)},
        "antagonist": {"name": "host_stream_s1", "fg": host(256 * MiB, FG_MS),
                       "bg": host(256 * MiB, BG_MS)},
    },
}


def check_one_device_actor(pair_name, pair):
    """Two processes cannot drive the one TGEN task FSM.  A pair with a device
    actor on BOTH sides would interleave register writes and corrupt both runs
    (and can wedge the DCOH), so it is refused rather than run."""
    # The concurrent pairs are (victim.fg, antagonist.bg) and
    # (antagonist.fg, victim.bg) - NOT fg vs fg, which never run together.
    # Checking fg/fg happened to give the right answer only because each role's
    # fg and bg are the same kind today; it would not survive an edit.
    for a, b in (("victim", "antagonist"), ("antagonist", "victim")):
        kinds = (pair[a]["fg"]["kind"], pair[b]["bg"]["kind"])
        if kinds.count("device") > 1:
            raise SystemExit(
                "[bw_contention] REFUSED %s: %s.fg and %s.bg are both device "
                "actors and would co-run.\n"
                "  Only one process may drive the TGEN task FSM."
                % (pair_name, a, b))
    for role in ("victim", "antagonist"):
        if pair[role]["fg"]["kind"] != pair[role]["bg"]["kind"]:
            raise SystemExit(
                "[bw_contention] REFUSED %s: %s has fg kind %s but bg kind %s; "
                "the solo and co arms would not be the same experiment."
                % (pair_name, role, pair[role]["fg"]["kind"],
                   pair[role]["bg"]["kind"]))


# ---------------------------------------------------------------------------
# Running
# ---------------------------------------------------------------------------

def build_argv(actor, args, case, tag, notes):
    return (["sudo", os.path.join(args.bin_dir, "bw_run"), "--bdf", args.bdf]
            + list(actor["flags"])
            + ["--imc", "--case", case, "--tag", tag,
               "--notes", notes, "--csv", args.csv_path])


def run_fg(argv, log_path):
    """Run a measured cell in the foreground.  Returns (rc, t0, t1).

    On timeout the whole process GROUP is signalled. argv[0] is `sudo`, which
    forks, so killing just the direct child would leave the real bw_run running
    and still driving the TGEN — and this wrapper's next act is to start
    another arm. Two live drivers on the one task FSM is the documented way to
    wedge this device beyond software recovery."""
    t0 = time.time()
    try:
        proc = subprocess.Popen(argv, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True,
                                start_new_session=True)
    except OSError as exc:
        t1 = time.time()
        with open(log_path, "a") as f:
            f.write("bw_contention: cannot exec: %s\n" % exc)
        return -2, t0, t1
    try:
        out = proc.communicate(timeout=CELL_TIMEOUT_S)[0] or ""
        rc = proc.returncode
    except subprocess.TimeoutExpired:
        rc = -1
        out = _kill_group(proc, "bw_contention", CELL_TIMEOUT_S)
    t1 = time.time()
    with open(log_path, "a") as f:
        f.write("$ %s\n" % " ".join(shlex.quote(a) for a in argv))
        f.write(out)
        f.write("\n[bw_contention] rc=%d elapsed=%.1fs\n\n" % (rc, t1 - t0))
    return rc, t0, t1


def start_bg(argv, log_path):
    """Launch the background actor.  Its stdout is kept so a failed background
    run is visible instead of silently turning a co-run into a solo one.

    A watcher thread records when the child ACTUALLY exited.  Without it the
    only available timestamp is when the parent got round to reaping - and the
    parent does not reap until after the foreground cell has finished, so a
    background run that died one second in would still be timestamped as
    outliving the measurement.  That made overlap_fraction identically 1.0 for
    every co arm and silently disabled the partial-overlap guard entirely."""
    f = open(log_path, "a")
    f.write("$ [background] %s\n" % " ".join(shlex.quote(a) for a in argv))
    f.flush()
    proc = subprocess.Popen(argv, stdout=f, stderr=subprocess.STDOUT,
                            start_new_session=True)
    bg = {"proc": proc, "file": f, "t0": time.time(), "exit_t": None}

    def _watch():
        proc.wait()
        bg["exit_t"] = time.time()

    th = threading.Thread(target=_watch, daemon=True)
    th.start()
    bg["thread"] = th
    return bg


def stop_bg(bg, log_path):
    """Wait for the background run to finish ON ITS OWN.

    A device-actor bw_run killed mid-task leaves an un-acked task in the TGEN
    FSM, which is one of the documented ways to wedge this device.  So this
    waits out BG_GRACE_S first and only then escalates, recording that it had
    to.  Returns (rc, t1, killed)."""
    proc, killed = bg["proc"], False
    try:
        proc.wait(timeout=BG_GRACE_S)
    except subprocess.TimeoutExpired:
        killed = True
        print("[bw_contention] WARNING: background run outlived its grace "
              "period; terminating (recorded as killed=1)")
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
            proc.wait(timeout=30)
        except (OSError, subprocess.TimeoutExpired):
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
                proc.wait(timeout=30)
            except (OSError, subprocess.TimeoutExpired):
                pass
    bg["thread"].join(timeout=5)
    # The watcher's timestamp, not "now": see start_bg.  Fall back to now only
    # if the watcher somehow never fired, and say so via a None-free value.
    t1 = bg["exit_t"] if bg["exit_t"] is not None else time.time()
    bg["file"].write("\n[bw_contention] background rc=%s elapsed=%.1fs killed=%d\n\n"
                     % (proc.returncode, t1 - bg["t0"], int(killed)))
    bg["file"].close()
    return proc.returncode, t1, killed


def overlap_fraction(fg_t0, fg_t1, bg_t0, bg_t1):
    """Fraction of the MEASURED window that the other actor was actually
    running for.  Anything below 1.0 means the co-run understates the
    interference, so it is reported rather than averaged away."""
    if fg_t1 <= fg_t0:
        return 0.0
    lo, hi = max(fg_t0, bg_t0), min(fg_t1, bg_t1)
    return max(0.0, (hi - lo)) / (fg_t1 - fg_t0)


# ---------------------------------------------------------------------------
# Selftest - no root, no hardware
# ---------------------------------------------------------------------------

def do_selftest() -> int:
    results = []

    # (a) every pair has at most one device actor
    bad = []
    for name, pair in PAIRS.items():
        try:
            check_one_device_actor(name, pair)
        except SystemExit:
            bad.append(name)
    results.append(("one device actor", not bad,
                    "%d pairs ok" % len(PAIRS) if not bad
                    else "both-device pairs: " + ", ".join(bad)))

    # (b) every host actor uses --setup none (or it would open the BAR)
    bad = []
    for name, pair in PAIRS.items():
        for role in ("victim", "antagonist"):
            for slot in ("fg", "bg"):
                a = pair[role][slot]
                if a["kind"] != "host":
                    continue
                fl = a["flags"]
                if "--setup" not in fl or fl[fl.index("--setup") + 1] != "none":
                    bad.append("%s.%s.%s" % (name, role, slot))
    results.append(("host actors are BAR-free", not bad,
                    "all host actors use --setup none" if not bad
                    else "offenders: " + ", ".join(bad)))

    # (c) background actors really are longer than foreground ones
    bad = []
    for name, pair in PAIRS.items():
        for role in ("victim", "antagonist"):
            fg, bg = pair[role]["fg"], pair[role]["bg"]
            key = "--duration-ms" if fg["kind"] == "host" else "--loops"
            fv = int(fg["flags"][fg["flags"].index(key) + 1])
            bv = int(bg["flags"][bg["flags"].index(key) + 1])
            if bv <= fv:
                bad.append("%s.%s (%s %d !> %d)" % (name, role, key, bv, fv))
    results.append(("background outlives foreground", not bad,
                    "all pairs sized" if not bad else "; ".join(bad)))

    # (d) overlap arithmetic
    checks = [
        (overlap_fraction(10, 12, 0, 100), 1.0, "fully covered"),
        (overlap_fraction(10, 12, 11, 100), 0.5, "half covered"),
        (overlap_fraction(10, 12, 50, 100), 0.0, "not covered"),
        (overlap_fraction(10, 10, 0, 100), 0.0, "zero-length window"),
    ]
    bad = ["%s: %.3f != %.3f" % (lbl, got, want)
           for got, want, lbl in checks if abs(got - want) > 1e-9]
    results.append(("overlap fraction", not bad,
                    "%d cases pass" % len(checks) if not bad else "; ".join(bad)))

    failed = 0
    for name, ok, detail in results:
        print("[%s] %-28s %s" % ("PASS" if ok else "FAIL", name, detail))
        failed += 0 if ok else 1
    print("[bw_contention] selftest: %d/%d checks passed"
          % (len(results) - failed, len(results)))
    return 1 if failed else 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def parse_args(argv=None):
    ap = argparse.ArgumentParser(
        formatter_class=argparse.RawDescriptionHelpFormatter, description=__doc__)
    ap.add_argument("--bdf", default=DEFAULT_BDF)
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--pairs", default=None,
                    help="comma-separated pair names (default: all of %s)"
                         % ",".join(PAIRS))
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--force-shared", action="store_true",
                    help="start even if another process is already driving the "
                         "TGEN / CLST / PMON")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    return ap.parse_args(argv)


def main(argv=None) -> int:
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except (AttributeError, ValueError):
        pass
    args = parse_args(argv)
    if args.selftest:
        return do_selftest()

    names = ([t.strip() for t in args.pairs.split(",") if t.strip()]
             if args.pairs else list(PAIRS))
    for n in names:
        if n not in PAIRS:
            print("[bw_contention] unknown pair %s (known: %s)"
                  % (n, ", ".join(PAIRS)))
            return 2
    for n in names:
        check_one_device_actor(n, PAIRS[n])

    if args.out_dir:
        out_dir = args.out_dir
    else:
        stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        out_dir = os.path.join("log", "bw_contention_%s" % stamp)
    args.csv_path = os.path.join(out_dir, "contention.csv")
    raw_dir = os.path.join(out_dir, "raw")

    if args.dry_run:
        for n in names:
            print("# pair %s: %s" % (n, PAIRS[n]["question"]))
            for role in ("victim", "antagonist"):
                for slot in ("fg", "bg"):
                    a = PAIRS[n][role][slot]
                    print("  %-10s %-3s %s" % (role, slot, " ".join(a["flags"])))
        return 0

    # This wrapper deliberately runs two bw_run processes at once, so it must
    # be even stricter than the sweeper about a THIRD party: its whole design
    # rests on exactly one of its own two processes being a device actor.
    if not preflight_exclusive(args.force_shared):
        return 2

    os.makedirs(raw_dir, exist_ok=True)
    print("[bw_contention] out-dir %s" % out_dir)
    reserve_hugepages([{"ws": 256 * MiB}])
    enable_bar(args.bdf)

    manifest = {"tool": "python/bandwidth/bw_contention.py",
                "started_utc": utc_now_iso(), "bdf": args.bdf,
                "out_dir": out_dir, "csv": args.csv_path,
                "reps": args.reps, "warmup_s": WARMUP_S, "arms": []}

    def save():
        with open(os.path.join(out_dir, "run_manifest.json"), "w") as f:
            json.dump(manifest, f, indent=2)
            f.write("\n")

    def solo(pair_name, role, rep):
        a = PAIRS[pair_name][role]["fg"]
        case = "%s.%s.solo" % (pair_name, role)
        tag = "%s__rep%d" % (sanitize(case), rep)
        log = os.path.join(raw_dir, tag + ".log")
        argv_ = build_argv(a, args, case, tag,
                           "pair=%s;role=%s;arm=solo;rep=%d" % (pair_name, role, rep))
        rc, t0, t1 = run_fg(argv_, log)
        print("[bw_contention] %-22s rep%d rc=%-3d %5.1fs" % (case, rep, rc, t1 - t0))
        return {"pair": pair_name, "role": role, "arm": "solo", "rep": rep,
                "rc": rc, "t0": t0, "t1": t1, "log": os.path.relpath(log, out_dir)}

    def co(pair_name, measured, other, rep):
        """Measure @measured in the foreground while @other runs in background."""
        m = PAIRS[pair_name][measured]["fg"]
        o = PAIRS[pair_name][other]["bg"]
        case = "%s.%s.co" % (pair_name, measured)
        tag = "%s__rep%d" % (sanitize(case), rep)
        log = os.path.join(raw_dir, tag + ".log")
        bg_log = os.path.join(raw_dir, tag + ".bg.log")

        bg = start_bg(build_argv(o, args, "%s.%s.bg" % (pair_name, other),
                                 tag + "_bg",
                                 "pair=%s;role=%s;arm=background;rep=%d"
                                 % (pair_name, other, rep)), bg_log)
        time.sleep(WARMUP_S)
        rc, t0, t1 = run_fg(build_argv(m, args, case, tag,
                                       "pair=%s;role=%s;arm=co;rep=%d"
                                       % (pair_name, measured, rep)), log)
        bg_rc, bg_t1, killed = stop_bg(bg, bg_log)
        ov = overlap_fraction(t0, t1, bg["t0"], bg_t1)
        # A background run that failed produced no traffic at all, so the
        # "co" number is really a second solo measurement wearing a co label.
        if bg_rc != 0:
            ov = 0.0
        flag = "" if ov >= 0.999 else "  OVERLAP %.2f - PARTIAL" % ov
        print("[bw_contention] %-22s rep%d rc=%-3d %5.1fs  bg_rc=%s%s"
              % (case, rep, rc, t1 - t0, bg_rc, flag))
        return {"pair": pair_name, "role": measured, "arm": "co", "rep": rep,
                "rc": rc, "t0": t0, "t1": t1, "overlap": round(ov, 4),
                "bg_role": other, "bg_rc": bg_rc, "bg_killed": int(killed),
                "log": os.path.relpath(log, out_dir)}

    t_start = time.time()
    for pair_name in names:
        print("[bw_contention] === %s: %s" % (pair_name, PAIRS[pair_name]["question"]))
        for rep in range(1, args.reps + 1):
            # Alternate which role goes first.  A fixed order lets slow drift
            # (frequency, thermals, page cache) land entirely on one arm and
            # masquerade as interference - the repo's standing rule is to
            # interleave arms rather than run A-then-B.
            roles = ("victim", "antagonist") if rep % 2 else ("antagonist", "victim")
            for role in roles:
                manifest["arms"].append(solo(pair_name, role, rep))
                save()
            for role in roles:
                other = "antagonist" if role == "victim" else "victim"
                manifest["arms"].append(co(pair_name, role, other, rep))
                save()

    manifest["finished_utc"] = utc_now_iso()
    manifest["wall_seconds"] = round(time.time() - t_start, 1)
    save()
    print("[bw_contention] done in %.0f s -> %s" % (time.time() - t_start, out_dir))

    summarize(args.csv_path, manifest, out_dir)
    return 0


def summarize(csv_path, manifest, out_dir):
    """Solo vs co, per pair and role.  Reports both deltas, which is the whole
    point of the four-arm design."""
    if not os.path.exists(csv_path):
        print("[bw_contention] no CSV produced")
        return
    rows = parse_bw_csv(csv_path)
    by = {}
    dropped = []
    for r in rows:
        case = r.get("case", "")
        if case.endswith(".bg"):
            continue
        mops = r.get("complete_mops")
        if mops is None:
            continue
        # bw_run deliberately emits its row even when the stream FAILED ("an
        # err= note is evidence, a missing row is not"), and it writes
        # complete_mops unconditionally - so a failed cell lands here as
        # 0.0000, or as a partial rate built from however many cycles the
        # engine managed before it gave up.  Either one dragged into a median
        # is a fabricated contention delta, so drop it and say so.
        err = r.get("notes_kv", {}).get("err")
        if err not in (None, "", "0") or mops <= 0:
            dropped.append((case, err, mops))
            continue
        by.setdefault(case, []).append(mops)
    if dropped:
        print("[bw_contention] dropped %d failed cell(s) from the medians:" % len(dropped))
        for case, err, mops in dropped:
            print("[bw_contention]   %-28s err=%s complete_mops=%s" % (case, err, mops))

    def med(vals):
        s = sorted(vals)
        n = len(s)
        return None if not n else (s[n // 2] if n % 2 else 0.5 * (s[n // 2 - 1] + s[n // 2]))

    lines = ["pair  role        solo_mops   co_mops   delta_%   n_solo n_co"]
    for pair_name in sorted({c.split(".")[0] for c in by}):
        for role in ("victim", "antagonist"):
            s = by.get("%s.%s.solo" % (pair_name, role), [])
            c = by.get("%s.%s.co" % (pair_name, role), [])
            ms, mc = med(s), med(c)
            if ms is None or mc is None:
                continue
            d = 100.0 * (mc - ms) / ms if ms else float("nan")
            lines.append("%-5s %-11s %9.2f %9.2f %9.2f %6d %5d"
                         % (pair_name, role, ms, mc, d, len(s), len(c)))
    text = "\n".join(lines)
    print("\n" + text)
    with open(os.path.join(out_dir, "summary.txt"), "w") as f:
        f.write(text + "\n")
        partial = [a for a in manifest["arms"]
                   if a.get("arm") == "co" and a.get("overlap", 1.0) < 0.999]
        if partial:
            f.write("\nPARTIAL OVERLAP - the antagonist was not running for the whole\n"
                    "measured window, so the interference here is UNDERSTATED by\n"
                    "roughly the uncovered fraction. Do not quote these deltas:\n")
            for a in partial:
                f.write("  %s.%s rep%d overlap=%.2f bg_rc=%s\n"
                        % (a["pair"], a["role"], a["rep"], a["overlap"],
                           a.get("bg_rc")))
        if dropped:
            f.write("\nDROPPED FAILED CELLS (excluded from every median above):\n")
            for case, err, mops in dropped:
                f.write("  %-28s err=%s complete_mops=%s\n" % (case, err, mops))


if __name__ == "__main__":
    sys.exit(main())
