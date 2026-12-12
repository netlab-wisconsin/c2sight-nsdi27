#!/usr/bin/env python3
"""host_device_queueing - does CXL device full-issue traffic inflate host TOR residency?

File:        python/experiments/host_queueing/host_device_queueing.py
Author:      Peichen Guo <pguo36@wisc.edu>
Plan:        doc/closed_issues/host_device_queueing_effect_plan.md
Results:     doc/closed_issues/host_device_queueing_effect.md
Scope:       CLOSED 2026-08-16.  The headline question:

    At matched host achieved bandwidth, does a full-issue device nc stream
    increase the host's mean TOR residency (TOR_OCCUPANCY.IA / TOR_INSERTS.IA)?

    plus the version-2 localization instruments: iMC RPQ/WPQ (`--imc-queue`),
    worker-core pending/stall (`--core-pmon`), and the home-side RRQ group
    (`--pmon-group 6`).

Matrix (plan section 4, fixed host socket 1, device hint nc):

    host_target   in {dram:0, dram:1}      (the host stream's home)
    device_target in {dram:0, dram:1}      (the device stream's home)
    threads       in {1,2,4,8,16,24,32}    (host stream threads)
    reps          = 16

Arms per cell, copied from the plan's section 5 design:

    1. host_solo       host streams alone,        BW_PMON_TORQ group
    2. device_solo     device streams alone,      BW_PMON_TORQ group
                       (proves the bg device is a full-issue stream: IO > 0)
    3. host_with_device  device bg + host fg,     BW_PMON_TORQ group on the fg

    The 4th arm (device_with_host, the symmetric question) is not run in
    milestone 1.

Safety, inherited from bw_contention.py:

    - ONE device actor per arm.  Two processes cannot drive the single TGEN
      task FSM; the host actor always uses --setup none so it never opens the
      BAR at all.
    - The background run is never killed mid-task: it is SIZED to outlive the
      foreground (WARMUP_S + work + matched IDLE window) and then waited for.
    - overlap_fraction of the foreground window is timestamped per co arm and
      recorded; rows below OVERLAP_MIN are excluded from the main conclusions.

Usage:
    sudo python3 python/experiments/host_queueing/host_device_queueing.py \
        [--bdf BDF] [--out-dir DIR] [--reps N] [--dry-run]
    python3 python/experiments/host_queueing/host_device_queueing.py --selftest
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

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "bandwidth"))
from bw_sweep import (  # noqa: E402
    DEFAULT_BDF, _kill_group, enable_bar, parse_bw_csv, preflight_exclusive,
    reserve_hugepages, sanitize, utc_now_iso,
)

MiB = 1024 * 1024

HOST_TARGETS   = ["dram:0", "dram:1"]
DEVICE_TARGETS = ["dram:0", "dram:1"]
THREADS        = [1, 2, 4, 8, 16, 24, 32]
DEFAULT_REPS   = 16                 # >= 16 per cell: the plots take the MEAN
                                    # over reps, so each point needs enough
                                    # samples for a stable average

HOST_WS   = 256 * MiB
DEVICE_WS = 32 * MiB
FG_MS     = 3000                    # host measured window (WORK + matched IDLE)
HOST_SOCKET = 1                     # the socket the CXL device hangs off
DEV_HINT = "nc"                     # milestone 1: the clean memory-only stream
PMON_GROUP_DEFAULT = "5"            # BW_PMON_TORQ
PMON_GROUP_NAMES = {"5": "torq", "6": "torq_remote"}

# Seconds of device run-up before the host foreground starts.
WARMUP_S = 7.0
# How long to wait for the background device to end ON ITS OWN (never killed
# mid-task: that is a documented way to wedge the DCOH).
BG_GRACE_S = 180.0
CELL_TIMEOUT_S = 600
# A co arm whose device did not cover this much of the foreground window is a
# partial measurement and is excluded from the main conclusions (plan section 5.3).
OVERLAP_MIN = 0.98

# Device loop sizing.  A 32 MiB set is 524288 lines per loop; with the
# TWO-PORT launch (--ports 2) the nc ruler measured 788 Mops/s on 2026-08-14
# (sanity run) -> ~0.665 ms per loop.  (The 397 Mops/s anchor in
# bw_contention.py is the historical single-port rate - do not reuse it.)
DEV_SOLO_LOOPS = 3000               # ~2 s foreground (sanity + rate)
DEV_BG_LOOPS   = 30000              # ~20 s at the measured rate; covers
                                    # WARMUP_S + 3 s work + 3 s idle with margin
                                    # even if host pressure halves the rate.


def dev_actor(target, loops, extra=()):
    """A device actor (plan section 5.2).  `loops` sets its duration."""
    return ["--actor", "device", "--dir", "rd", "--hint", DEV_HINT,
            "--setup", "cold", "--target", target,
            "--ws-bytes", str(DEVICE_WS), "--hp", "2M",
            "--loops", str(loops), "--max-times", "262144",
            "--chain", "queued", "--ports", "2"] + list(extra)


def host_actor(target, threads, extra=()):
    """A host actor (plan section 5.1).  ALWAYS --setup none: it must not open
    the BAR, or it would collide with the device actor it co-runs against."""
    return ["--actor", "host", "--dir", "rd", "--target", target,
            "--setup", "none", "--ws-bytes", str(HOST_WS), "--hp", "2M",
            "--threads", str(threads), "--duration-ms", str(FG_MS),
            "--op-socket", str(HOST_SOCKET)] + list(extra)


def build_argv(flags, args, case, tag, notes, pmon=True, host_extra=True):
    """pmon=False for the background device arm: the CHA PMON is singleton
    hardware and the host foreground programs it.  The co-run split is then
    BG device = TGEN BAR only, FG host = CHA PMON only — no shared box.

    host_extra gates the host-arm-only instruments (--core-pmon needs the
    worker CPU list); --imc-queue rides on the solo/foreground arms only for
    the same reason the pmon group does: the BG device must stay counter-free
    or the two processes multiplex the shared iMC box counters."""
    argv = (["sudo", os.path.join(args.bin_dir, "bw_run"), "--bdf", args.bdf]
            + list(flags)
            + ["--case", case, "--tag", tag, "--notes", notes,
               "--csv", args.csv_path])
    if pmon:
        argv += ["--pmon-group", args.pmon_group]
    if host_extra and args.imc_queue:
        argv += ["--imc-queue"]
    if host_extra and args.core_pmon:
        argv += ["--core-pmon"]
    return argv


def run_fg(argv, log_path):
    """Run a measured cell in the foreground.  Returns (rc, t0, t1).

    On timeout the whole process GROUP is signalled — argv[0] is `sudo`, which
    forks, so killing just the direct child would leave the real bw_run
    running and still driving the TGEN."""
    t0 = time.time()
    try:
        proc = subprocess.Popen(argv, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True,
                                start_new_session=True)
    except OSError as exc:
        t1 = time.time()
        with open(log_path, "a") as f:
            f.write("host_device_queueing: cannot exec: %s\n" % exc)
        return -2, t0, t1
    try:
        out = proc.communicate(timeout=CELL_TIMEOUT_S)[0] or ""
        rc = proc.returncode
    except subprocess.TimeoutExpired:
        rc = -1
        out = _kill_group(proc, "host_device_queueing", CELL_TIMEOUT_S)
    t1 = time.time()
    with open(log_path, "a") as f:
        f.write("$ %s\n" % " ".join(shlex.quote(a) for a in argv))
        f.write(out)
        f.write("\n[host_device_queueing] rc=%d elapsed=%.1fs\n\n" % (rc, t1 - t0))
    return rc, t0, t1


def start_bg(argv, log_path):
    """Launch the background device actor.  A watcher thread records when the
    child ACTUALLY exited (without it, a background run that died one second in
    would be timestamped as outliving the measurement and overlap_fraction
    would be identically 1.0)."""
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
    """Wait for the background run to finish ON ITS OWN, then a generous grace
    period, and only then escalate.  Returns (rc, t1, killed)."""
    proc, killed = bg["proc"], False
    try:
        proc.wait(timeout=BG_GRACE_S)
    except subprocess.TimeoutExpired:
        killed = True
        print("[host_device_queueing] WARNING: background run outlived its "
              "grace period; terminating (recorded as killed=1)")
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
    t1 = bg["exit_t"] if bg["exit_t"] is not None else time.time()
    bg["file"].write("\n[host_device_queueing] background rc=%s elapsed=%.1fs killed=%d\n\n"
                     % (proc.returncode, t1 - bg["t0"], int(killed)))
    bg["file"].close()
    return proc.returncode, t1, killed


def overlap_fraction(fg_t0, fg_t1, bg_t0, bg_t1):
    """Fraction of the MEASURED window that the device was actually running
    for.  Below OVERLAP_MIN the co-run understates the interference."""
    if fg_t1 <= fg_t0:
        return 0.0
    lo, hi = max(fg_t0, bg_t0), min(fg_t1, bg_t1)
    return max(0.0, (hi - lo)) / (fg_t1 - fg_t0)


def uncore_pin(cpus=(0, 32)):
    """Pin the uncore clock (MSR 0x620) min=max on both sockets so TOR
    occupancy cycles mean the same nanoseconds in every arm.  Returns the
    before/after report for the manifest; the caller restores the `before`
    values at the end.  Plan section 7: the manifest must record both."""
    report = {}
    for cpu in cpus:
        r = subprocess.run(["sudo", "rdmsr", "-p", str(cpu), "0x620"],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           text=True, timeout=30)
        if r.returncode != 0:
            report[str(cpu)] = {"error": (r.stdout or "").strip()}
            continue
        try:
            v = int(r.stdout.strip(), 16)
        except ValueError:
            report[str(cpu)] = {"error": "unparsable: %r" % r.stdout.strip()}
            continue
        rmax = v & 0x7F
        nv = (v & ~(0x7F | (0x7F << 8))) | rmax | (rmax << 8)
        w = subprocess.run(["sudo", "wrmsr", "-p", str(cpu), "0x620", hex(nv)],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           text=True, timeout=30)
        report[str(cpu)] = {"before": hex(v), "after": hex(nv),
                            "ratio": rmax, "ok": w.returncode == 0}
    return report


def uncore_restore(report):
    for cpu, rec in report.items():
        if "before" not in rec:
            continue
        subprocess.run(["sudo", "wrmsr", "-p", cpu, "0x620", rec["before"]],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, timeout=30)


def pmon_unfreeze(cpus=(0, 32)):
    """Clear the global uncore-PMON freeze (MSR 0x2ff0) before the sweep — a
    tool that exited frozen zeroes every later CHA read silently."""
    for cpu in cpus:
        subprocess.run(["sudo", "wrmsr", "-p", str(cpu), "0x2ff0", "0"],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, timeout=30)


# ---------------------------------------------------------------------------
# Selftest - no root, no hardware
# ---------------------------------------------------------------------------

def do_selftest() -> int:
    results = []

    # (a) exactly one actor kind per concurrent pair: co arms pair the host fg
    # with the device bg; the host uses --setup none so it never opens the BAR.
    h = host_actor("dram:1", 8)
    d = dev_actor("dram:1", DEV_BG_LOOPS)
    results.append(("host uses --setup none", h[h.index("--setup") + 1] == "none", "ok"))
    results.append(("device is a device", d[d.index("--actor") + 1] == "device", "ok"))

    # (b) background sizing outlives WARMUP_S + fg process at the measured rate
    bg_s = DEV_BG_LOOPS * 524288 / 788e6
    fg_process_s = WARMUP_S + FG_MS / 1e3 * 2   # work + matched IDLE window
    results.append(("bg covers warmup+fg at measured rate",
                    bg_s > fg_process_s, "%.1f s > %.1f s" % (bg_s, fg_process_s)))

    # (c) overlap arithmetic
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

    # (d) matrix arithmetic
    cells = (len(HOST_TARGETS) * len(DEVICE_TARGETS) * len(THREADS)
             * DEFAULT_REPS + len(DEVICE_TARGETS) * DEFAULT_REPS)
    results.append(("matrix size", cells > 0, "%d co+solo cells" % cells))

    failed = 0
    for name, ok, detail in results:
        print("[%s] %-32s %s" % ("PASS" if ok else "FAIL", name, detail))
        failed += 0 if ok else 1
    print("[host_device_queueing] selftest: %d/%d checks passed"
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
    ap.add_argument("--host-targets", default=",".join(HOST_TARGETS),
                    help="comma-separated (default dram:0,dram:1)")
    ap.add_argument("--device-targets", default=",".join(DEVICE_TARGETS))
    ap.add_argument("--threads", default=",".join(map(str, THREADS)))
    ap.add_argument("--reps", type=int, default=DEFAULT_REPS)
    ap.add_argument("--pmon-group", default=PMON_GROUP_DEFAULT,
                    help="BW_PMON group id (default 5=torq; 6=torq_remote)")
    ap.add_argument("--imc-queue", action="store_true",
                    help="iMC RPQ/WPQ occupancy+inserts on host arms and "
                         "device_solo")
    ap.add_argument("--core-pmon", action="store_true",
                    help="worker-core pending/stall counters on host arms")
    ap.add_argument("--force-shared", action="store_true")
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

    h_targets = [t.strip() for t in args.host_targets.split(",") if t.strip()]
    d_targets = [t.strip() for t in args.device_targets.split(",") if t.strip()]
    threads   = [int(t) for t in args.threads.split(",") if t.strip()]

    if args.out_dir:
        out_dir = args.out_dir
    else:
        stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        out_dir = os.path.join("log", "host_queueing_%s" % stamp)
    args.csv_path = os.path.join(out_dir, "host_device_queueing_raw.csv")
    logs_dir = os.path.join(out_dir, "logs")

    if args.dry_run:
        for h in h_targets:
            for d in d_targets:
                for t in threads:
                    print("# %s %s T%d" % (h, d, t))
                    print("  host_solo      %s" % " ".join(host_actor(h, t)))
                    print("  host_with_dev  %s" % " ".join(host_actor(h, t)))
                    print("  dev_bg         %s" % " ".join(
                        dev_actor(d, DEV_BG_LOOPS)))
        print("# device_solo    %s" % " ".join(dev_actor(d_targets[0], DEV_SOLO_LOOPS)))
        return 0

    if not preflight_exclusive(args.force_shared):
        return 2

    os.makedirs(logs_dir, exist_ok=True)
    print("[host_device_queueing] out-dir %s" % out_dir)
    print("[host_device_queueing] milestone 1: BW_PMON_TORQ only "
          "(no iMC/core localization - see plan section 11)")

    pmon_unfreeze()
    uncore = uncore_pin()
    huge = reserve_hugepages([{"ws": HOST_WS + DEVICE_WS}])   # both run at once
    enable_bar(args.bdf)

    manifest = {"tool": "python/experiments/host_queueing/host_device_queueing.py",
                "plan": "doc/closed_issues/host_device_queueing_effect_plan.md",
                "milestone": 1,
                "started_utc": utc_now_iso(), "bdf": args.bdf,
                "out_dir": out_dir, "csv": args.csv_path,
                "host_targets": h_targets, "device_targets": d_targets,
                "host_socket": HOST_SOCKET, "threads": threads,
                "reps": args.reps, "duration_ms": FG_MS,
                "host_ws_bytes": HOST_WS, "device_ws_bytes": DEVICE_WS,
                "device_hint": DEV_HINT,
                "pmon_group": PMON_GROUP_NAMES.get(args.pmon_group, args.pmon_group),
                "imc_queue": args.imc_queue, "core_pmon": args.core_pmon,
                "warmup_s": WARMUP_S, "overlap_min": OVERLAP_MIN,
                "uncore_pin": uncore, "hugepages": huge,
                "arms": []}

    def save():
        with open(os.path.join(out_dir, "manifest.json"), "w") as f:
            json.dump(manifest, f, indent=2)
            f.write("\n")

    def note(*kv):
        return ";".join("%s=%s" % pair for pair in kv) + ";plan=host_device_queueing"

    def log_path_for(tag, suffix=""):
        return os.path.join(logs_dir, tag + suffix + ".log")

    def run_solo_host(h, d, t, rep):
        case = "hostq_H%s_D%s_T%02d_host_solo" % (h[-1], d[-1], t)
        tag = "%s__rep%d" % (sanitize(case), rep)
        argv_ = build_argv(host_actor(h, t), args, case, tag,
                           note(("arm", "host_solo"), ("host_target", h),
                                ("device_target", d), ("host_socket", HOST_SOCKET),
                                ("threads", t), ("rep", rep),
                                ("pmon_group", PMON_GROUP_NAMES.get(args.pmon_group, args.pmon_group))))
        rc, t0, t1 = run_fg(argv_, log_path_for(tag))
        print("[host_device_queueing] %-28s rep%d rc=%-3d %5.1fs"
              % (case, rep, rc, t1 - t0))
        return {"arm": "host_solo", "case": case, "tag": tag, "rep": rep,
                "host_target": h, "device_target": d, "threads": t,
                "rc": rc, "t0": t0, "t1": t1,
                "log": os.path.relpath(log_path_for(tag), out_dir)}

    def run_solo_device(d, rep):
        case = "hostq_dev_D%s_solo" % d[-1]
        tag = "%s__rep%d" % (sanitize(case), rep)
        # The solo device arm runs ALONE, so it may carry --imc-queue (the
        # device's own RPQ witness); --core-pmon would be refused for a
        # device actor and is deliberately not passed.
        extra = ("--imc-queue",) if args.imc_queue else ()
        argv_ = build_argv(dev_actor(d, DEV_SOLO_LOOPS, extra=extra), args,
                           case, tag,
                           note(("arm", "device_solo"), ("device_target", d),
                                ("rep", rep),
                                ("pmon_group", PMON_GROUP_NAMES.get(args.pmon_group, args.pmon_group))),
                           host_extra=False)
        rc, t0, t1 = run_fg(argv_, log_path_for(tag))
        print("[host_device_queueing] %-28s rep%d rc=%-3d %5.1fs"
              % (case, rep, rc, t1 - t0))
        return {"arm": "device_solo", "case": case, "tag": tag, "rep": rep,
                "host_target": "", "device_target": d, "threads": 0,
                "rc": rc, "t0": t0, "t1": t1,
                "log": os.path.relpath(log_path_for(tag), out_dir)}

    def run_co(h, d, t, rep):
        case = "hostq_H%s_D%s_T%02d_co" % (h[-1], d[-1], t)
        tag = "%s__rep%d" % (sanitize(case), rep)
        fg_log = log_path_for(tag)
        bg_log = log_path_for(tag, ".bg")

        bg_case = "hostq_dev_D%s_bg" % d[-1]
        bg = start_bg(build_argv(dev_actor(d, DEV_BG_LOOPS), args, bg_case,
                                 tag + "_bg",
                                 note(("arm", "device_bg"),
                                      ("device_target", d), ("rep", rep)),
                                 pmon=False, host_extra=False),
                      bg_log)
        time.sleep(WARMUP_S)
        rc, t0, t1 = run_fg(build_argv(host_actor(h, t), args, case, tag,
                                       note(("arm", "co"), ("host_target", h),
                                            ("device_target", d),
                                            ("host_socket", HOST_SOCKET),
                                            ("threads", t), ("rep", rep),
                                            ("pmon_group", PMON_GROUP_NAMES.get(args.pmon_group, args.pmon_group)))),
                            fg_log)
        bg_rc, bg_t1, killed = stop_bg(bg, bg_log)
        ov = overlap_fraction(t0, t1, bg["t0"], bg_t1)
        if bg_rc != 0:                  # a dead bg produced no traffic: the "co"
            ov = 0.0                     # number is a second solo measurement
        flag = "" if ov >= OVERLAP_MIN else "  OVERLAP %.2f - PARTIAL" % ov
        print("[host_device_queueing] %-28s rep%d rc=%-3d %5.1fs  bg_rc=%s%s"
              % (case, rep, rc, t1 - t0, bg_rc, flag))
        return {"arm": "co", "case": case, "tag": tag, "rep": rep,
                "host_target": h, "device_target": d, "threads": t,
                "rc": rc, "t0": t0, "t1": t1, "overlap": round(ov, 4),
                "bg_rc": bg_rc, "bg_killed": int(killed),
                "log": os.path.relpath(fg_log, out_dir)}

    t_start = time.time()
    for d in d_targets:                 # device_solo first: proves full issue
        for rep in range(1, args.reps + 1):
            manifest["arms"].append(run_solo_device(d, rep))
            save()

    for h in h_targets:
        for d in d_targets:
            print("[host_device_queueing] === H%s-D%s (host->%s, device->%s)"
                  % (h[-1], d[-1], h, d))
            for t in threads:
                for rep in range(1, args.reps + 1):
                    # Alternate arm order per rep so slow drift (frequency,
                    # thermals) does not land entirely on one arm.
                    arms = ((run_solo_host, run_co) if rep % 2
                            else (run_co, run_solo_host))
                    for fn in arms:
                        manifest["arms"].append(fn(h, d, t, rep))
                        save()

    uncore_restore(uncore)
    manifest["finished_utc"] = utc_now_iso()
    manifest["wall_seconds"] = round(time.time() - t_start, 1)
    save()
    print("[host_device_queueing] done in %.0f s -> %s" % (time.time() - t_start, out_dir))
    print("[host_device_queueing] next: analyze_host_device_queueing.py "
          "--csv %s --manifest %s" % (args.csv_path,
                                      os.path.join(out_dir, "manifest.json")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
