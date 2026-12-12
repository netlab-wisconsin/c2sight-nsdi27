#!/usr/bin/env python3
"""dev_victim_sweep - the DEVICE is the victim, the whole host socket is the antagonist.

File:        python/experiments/sf_cliff_two_sided/dev_victim_sweep.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Experiment B of doc/specs/2026-08-13-sf-cliff-two-sided-pressure-experiment-plan.md.

    THE QUESTION.  While every physical core of the device's own socket
    hammers a private, L2-resident slice -- the largest snoop-filter and
    private-cache load the host can generate -- does the device's CXL.cache
    bandwidth or per-op latency move?

    This is the reciprocal of Experiment A (sf_cliff_probe --mode hmc-pressure,
    where the device pushes and the host is measured).  It matters because the
    two directions have very different leverage.  The device can hold at most
    4096 host-memory lines (2 slices x 512 sets x 4 ways, IP UG p14), which is
    0.4 % of the ~1 Mi lines 32 host cores can hold -- so A is under-powered by
    construction.  B is not: the host side is the big one.

    THE X AXIS IS THE DEVICE'S WORKING SET, AND IT CROSSES A CLIFF.  Below
    256 KiB the device's own DCOH cache serves every op after the first lap
    (~400 Mops/s, one op per 2.5 ns PLD cycle); above it every op goes to the
    host and the allocating hints clamp at ~127 Mops/s.  If host private-cache
    pressure back-invalidates the device's tracked lines, the hit regime is
    exactly where it must show: those hits become misses and the rate falls by
    up to 3.1x.  A flat ratio through the hit regime is therefore a strong
    null, not a weak one.

    FOUR ARMS PER POINT, WHICH IS WHAT THE FIGURE NEEDS:

        bw  solo   device open-loop stream, host idle
        bw  co     the same, with 32 host cores reading their own L2s
        lat solo   device --serialize (one outstanding op), host idle
        lat co     the same, under host pressure

    THE ANTAGONIST IS HOT, NOT COLD.  --setup none (so it never opens the BAR
    and cannot collide with the device actor over the single TGEN task FSM) and
    NO --cold-pass: each worker re-reads its own slice for the whole window, so
    at <= 2 MiB per core the slice lives in that core's L2 and the load is
    private-cache residency + snoop-filter entries, NOT memory bandwidth.  That
    distinction is the experiment: a cold stream would be an iMC-pressure test,
    which bw_contention.py already covers as pair C1.

    WHY SOLO AND CO ARE MEASURED THE SAME WAY.  Both are short foreground cells
    taken entirely inside the other side's steady state, and both use the same
    loop count at the same window, so the small-window requeue artifact (a
    128 KiB pass is only ~330 ns of engine work against a ~10 us host requeue,
    so duty is low and the WALL rate is not a memory rate) divides out of the
    ratio.  The ratio is the instrument; the absolute Mops/s is the hardware
    frame number and is reported beside it, never instead of it.

Usage:
    sudo python3 python/experiments/sf_cliff_two_sided/dev_victim_sweep.py \
        --out-dir log/sf_cliff_two_sided/<stamp>/B_dev_victim
    python3 python/experiments/sf_cliff_two_sided/dev_victim_sweep.py --selftest
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import subprocess
import sys
import time

_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(_HERE, "..", "..", "bandwidth"))

from bw_sweep import (  # noqa: E402
    DEFAULT_BDF, enable_bar, parse_bw_csv, preflight_exclusive,
    reserve_hugepages, sanitize, utc_now_iso,
)
from bw_contention import run_fg, start_bg, stop_bg, overlap_fraction  # noqa: E402

KiB = 1024
MiB = 1024 * 1024

# The device working-set ladder.  It straddles the 256 KiB DCOH host-memory
# cache on both sides, because the whole point is to compare a hit regime with
# a miss regime under the same host pressure.
WINDOWS = [32 * KiB, 64 * KiB, 128 * KiB, 256 * KiB, 512 * KiB,
           1 * MiB, 2 * MiB, 4 * MiB, 8 * MiB]

# The allocation is pinned at >= 2 MiB so every point is hugetlb-backed and
# PA-contiguous; only the WALKED prefix varies.  Sizing the allocation itself
# below 2 MiB forces 4 KiB pages, whose scattered layout turns the capacity
# knee into a conflict ramp -- the trap that produced this project's retracted
# "128 KiB DCOH" number.
WINDOW_MIN_ALLOC = 2 * MiB

# Hints.  `shared` is the headline (it allocates in the DCOH, so it has a hit
# regime to lose); `nc` is the control (RdCurr never allocates in either device
# cache, so it has no hit regime and no host SF entry -- if nc moves as much as
# shared, the effect is traffic, not tracking).
HINTS = ["shared", "nc"]

# Only used to size loop counts so a cell lands near TARGET_*_OPS.  NEVER
# published, never compared against: the achieved rate comes from the row.
def _rate_guess(hint: str, window: int) -> float:
    if hint == "nc":
        return 398.0                      # RdCurr never hits a device cache
    return 400.0 if window <= 256 * KiB else 127.0

TARGET_BW_OPS  = 120_000_000   # ~0.3 s at 400 Mops/s, ~0.95 s at 127
TARGET_SER_OPS = 300_000       # ~0.15-0.3 s of serialized ops
MAX_LOOPS      = 500_000
DEV_MAX_TIMES  = 262144

# Host antagonist: 32 physical cores of socket 1, F bytes each.  2 MiB/core is
# the maximum nominal private footprint on this part (32 x 2 MiB = 64 MiB =
# 1 Mi lines), i.e. the largest snoop-filter load the host can create.
#
# SPELLED OUT, NOT "32-63": bw_run's --cpus parser takes a comma list only and
# refuses a range, unlike sf_cliff_probe's.  The two tools disagree and the
# plan document uses the range form, so this is the one place that has to know.
HOST_CPUS   = ",".join(str(c) for c in range(32, 64))
HOST_F_CORE = 2 * MiB
HOST_NCORE  = 32

# The host footprint ladder, per core.  Two regimes, and they load DIFFERENT
# host structures:
#   2 MiB  exactly the per-core L2. Maximum RESIDENT private-line count -- the
#          largest snoop-filter occupancy 32 cores can create (1 Mi entries) --
#          with almost no eviction traffic once it is warm.
#   4 MiB  2x the L2, so every core thrashes: the resident count is the same
#          2 MiB but the SF INSERT RATE is maximal and the socket's 60 MiB LLC
#          is in play. If the device's tracked lines are evicted by SF pressure
#          rather than by SF occupancy, this is the arm that shows it.
HOST_FS = [2 * MiB, 4 * MiB]

WARMUP_S = 7.0     # host workers pin, then P-state ramp; the PCU is slow
# Sized to just outlive WARMUP_S + both foreground cells, NOT generously: the
# wrapper waits the background run out rather than killing it (a killed device
# actor can wedge the TGEN), so every second of surplus is a second of dead
# wall clock per group. The selftest asserts the margin is still positive.
BG_MS    = 25000


def loops_for(window: int, hint: str, mode: str) -> int:
    lines = max(1, window // 64)
    target = TARGET_SER_OPS if mode == "lat" else TARGET_BW_OPS
    if mode == "bw":
        # Keep the wall time roughly constant across the ladder rather than the
        # op count: below the capacity edge the device runs 3.1x faster.
        target = int(TARGET_BW_OPS * _rate_guess(hint, window) / 127.0 / 3.15)
        target = max(target, 20_000_000)
    return max(2, min(MAX_LOOPS, target // lines))


def dev_argv(args, hint, window, mode, case, tag, notes):
    alloc = max(WINDOW_MIN_ALLOC, window)
    argv = ["sudo", os.path.join(args.bin_dir, "bw_run"), "--bdf", args.bdf,
            "--actor", "device", "--dir", "rd", "--hint", hint,
            "--target", "dram:1", "--setup", "cold",
            "--ws-bytes", str(alloc), "--window-bytes", str(window), "--hp", "2M",
            "--loops", str(loops_for(window, hint, mode)),
            "--max-times", str(DEV_MAX_TIMES), "--chain", "queued"]
    if mode == "lat":
        argv += ["--serialize"]
    if args.imc:
        # The miss witness: never publish a device
        # bandwidth number without one -- hit and miss differ by 3.1x and a
        # bare Mops/s cannot tell them apart.
        argv += ["--imc"]
    argv += ["--case", case, "--tag", tag, "--notes", notes, "--csv", args.csv_path]
    return argv


def expand_cpus(spec: str) -> str:
    """'32-63,0' -> '32,33,...,63,0'.  bw_run's --cpus parser takes a comma
    list ONLY and refuses a range, unlike sf_cliff_probe's; every range in this
    file is expanded here so that difference lives in one place."""
    out = []
    for tok in spec.split(","):
        tok = tok.strip()
        if not tok:
            continue
        if "-" in tok:
            a, b = tok.split("-", 1)
            out.extend(range(int(a), int(b) + 1))
        else:
            out.append(int(tok))
    return ",".join(str(c) for c in out)


def host_argv(args, host_f, case, tag, notes):
    """The antagonist.  --setup none is not a preference: a host actor that
    opened the BAR would be a second process on the single TGEN task FSM, which
    is one of this project's two documented power-cycle-only failures.

    NO --cold-pass, deliberately.  Cold-pass flushes the window before every
    timed pass, which turns the antagonist into an iMC/memory-bandwidth source
    -- a different experiment, and one bw_contention.py pair C1 already runs.
    Here the loop re-reads its own slice, so at host_f <= 2 MiB it never leaves
    the core's private cache and the load is exactly private-cache residency
    plus the snoop-filter entries that track it."""
    cpus = expand_cpus(args.host_cpus)
    ncpu = len(cpus.split(","))
    return ["sudo", os.path.join(args.bin_dir, "bw_run"), "--bdf", args.bdf,
            "--actor", "host", "--dir", "rd", "--target", args.host_target,
            "--setup", "none",
            "--ws-bytes", str(ncpu * host_f), "--hp", "2M",
            "--cpus", cpus, "--op-socket", args.host_target.split(":")[-1],
            "--duration-ms", str(args.bg_ms),
            "--case", case, "--tag", tag, "--notes", notes, "--csv", args.csv_path]


def pin_uncore(on: bool) -> None:
    """Pin the uncore clock (MSR 0x620) across the whole sweep.

    Not cosmetic.  With 32 host cores busy the PCU raises the uncore frequency,
    which makes the DEVICE's path through the host FASTER -- so an unpinned
    co-run mixes an interference effect with an opposite-signed frequency
    effect.  0x1717 = 2.3 GHz min=max; 0x817 is the stock setting."""
    val = "0x1717" if on else "0x817"
    for pkg_cpu in ("0", "32"):
        try:
            subprocess.run(["sudo", "wrmsr", "-p", pkg_cpu, "0x620", val],
                           check=False, capture_output=True)
        except OSError:
            pass


def unfreeze_uncore_pmon() -> None:
    """Our own tools exit leaving MSR 0x2ff0 bit 0
    set on both packages, after which every programmable uncore counter reads
    exactly 0.  --imc goes through perf_event_open on the iMC boxes, so a stale
    freeze makes the miss witness silently dead rather than absent."""
    for pkg_cpu in ("0", "32"):
        subprocess.run(["sudo", "wrmsr", "-p", pkg_cpu, "0x2ff0", "0"],
                       check=False, capture_output=True)


def do_selftest() -> int:
    ok = []

    # (a) loop counts land in a sane wall-time band at every ladder point
    bad = []
    for h in HINTS:
        for w in WINDOWS:
            for m in ("bw", "lat"):
                n = loops_for(w, h, m)
                ops = n * (w // 64)
                secs = ops / (_rate_guess(h, w) * 1e6) if m == "bw" else ops * 6e-7
                if not (0.05 <= secs <= 8.0):
                    bad.append("%s/%s/%dK -> %d loops = %.2f s" % (h, m, w // KiB, n, secs))
    ok.append(("cell wall time 0.05-8 s", not bad, "%d cells" % (len(HINTS) * len(WINDOWS) * 2)
               if not bad else "; ".join(bad[:6])))

    # (b) the background host run outlives warmup + both foreground cells
    worst = 0.0
    for h in HINTS:
        for w in WINDOWS:
            for m in ("bw", "lat"):
                n = loops_for(w, h, m)
                ops = n * (w // 64)
                worst = max(worst, ops / (_rate_guess(h, w) * 1e6) if m == "bw"
                            else ops * 6e-7)
    # x3 because the point of the co arm is that the device MIGHT slow down --
    # a background window sized for the solo duration would end mid-measurement
    # exactly when the experiment succeeds. +1.5 s each is the measured bw_run
    # start-up (allocate, mlock, open the BAR, --setup cold), doubled.
    need = WARMUP_S + 2 * (3.0 * worst + 1.5)
    ok.append(("background outlives foreground (x3 slowdown allowance)",
               BG_MS / 1000.0 > need,
               "bg %.0f s vs needed %.1f s" % (BG_MS / 1000.0, need)))

    # (c) the host actor never opens the BAR, and its cpu list is in the form
    #     bw_run's parser actually accepts (a comma list; it refuses "32-63")
    class _A:
        bin_dir, bdf, csv_path, bg_ms = "bin", DEFAULT_BDF, "/dev/null", BG_MS
        host_cpus, host_target = HOST_CPUS, "dram:1"
    hv = host_argv(_A, HOST_F_CORE, "c", "t", "n")
    ok.append(("host actor is BAR-free",
               "--setup" in hv and hv[hv.index("--setup") + 1] == "none",
               " ".join(hv[hv.index("--actor"):hv.index("--actor") + 8])))
    cl = hv[hv.index("--cpus") + 1]
    ok.append(("host cpu list is comma-form",
               "-" not in cl and len(cl.split(",")) == HOST_NCORE,
               "%d cpus: %s..." % (len(cl.split(",")), cl[:14])))

    # (d) the device allocation is never below one hugepage
    bad = [w for w in WINDOWS if max(WINDOW_MIN_ALLOC, w) < 2 * MiB]
    ok.append(("device allocation >= 2 MiB at every point", not bad,
               "%d windows" % len(WINDOWS) if not bad else str(bad)))

    fails = 0
    for name, good, detail in ok:
        print("[%s] %-38s %s" % ("PASS" if good else "FAIL", name, detail))
        fails += 0 if good else 1
    print("[dev_victim_sweep] selftest: %d/%d passed" % (len(ok) - fails, len(ok)))
    return 1 if fails else 0


def parse_args(argv=None):
    ap = argparse.ArgumentParser(
        formatter_class=argparse.RawDescriptionHelpFormatter, description=__doc__)
    ap.add_argument("--bdf", default=DEFAULT_BDF)
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--reps", type=int, default=2)
    ap.add_argument("--hints", default=",".join(HINTS))
    ap.add_argument("--windows", default=None,
                    help="comma list of device window bytes (default: the ladder)")
    ap.add_argument("--host-fs", default=",".join(str(f) for f in HOST_FS),
                    help="comma list of host antagonist footprints PER CORE, bytes "
                         "(default 2 MiB = the L2 edge, and 4 MiB = L2 thrash)")
    ap.add_argument("--host-cpus", default=HOST_CPUS,
                    help="host antagonist cpus; ranges allowed and expanded "
                         "(default: the 32 physical cores of socket 1, the "
                         "device's own socket). Use 0-31 for the far-socket "
                         "placement control")
    ap.add_argument("--host-target", default="dram:1",
                    help="where the host antagonist's buffer lives (default "
                         "dram:1). dram:0 with --host-cpus 32-63 keeps the "
                         "socket-1 SF/LLC load but moves the DRAM traffic off "
                         "the device's socket")
    ap.add_argument("--label", default="",
                    help="free-form tag copied into the case name, so a control "
                         "phase does not collide with the main sweep's rows")
    ap.add_argument("--bg-ms", type=int, default=BG_MS)
    ap.add_argument("--no-imc", dest="imc", action="store_false", default=True)
    ap.add_argument("--no-pin-uncore", dest="pin_uncore", action="store_false",
                    default=True)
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

    hints = [h.strip() for h in args.hints.split(",") if h.strip()]
    windows = ([int(w) for w in args.windows.split(",")] if args.windows
               else list(WINDOWS))
    host_fs = [int(f) for f in args.host_fs.split(",") if f.strip()]

    out_dir = args.out_dir or os.path.join(
        "log", "sf_cliff_two_sided",
        "B_dev_victim_" + datetime.datetime.now().strftime("%Y%m%d_%H%M%S"))
    args.csv_path = os.path.join(out_dir, "dev_victim.csv")
    raw_dir = os.path.join(out_dir, "raw")

    if args.dry_run:
        for h in hints:
            for w in windows:
                for m in ("bw", "lat"):
                    print("%-7s %-4s %8d B  loops=%d" % (h, m, w, loops_for(w, h, m)))
        print("cells: %d groups x 4 arms x %d reps"
              % (len(hints) * len(windows), args.reps))
        return 0

    if not preflight_exclusive(args.force_shared):
        return 2

    os.makedirs(raw_dir, exist_ok=True)
    print("[dev_victim] out-dir %s" % out_dir)
    nhost = len(expand_cpus(args.host_cpus).split(","))
    reserve_hugepages([{"ws": nhost * max(host_fs)}, {"ws": 8 * MiB}])
    enable_bar(args.bdf)
    unfreeze_uncore_pmon()
    if args.pin_uncore:
        pin_uncore(True)

    manifest = {"tool": "python/experiments/sf_cliff_two_sided/dev_victim_sweep.py",
                "started_utc": utc_now_iso(), "bdf": args.bdf, "out_dir": out_dir,
                "csv": args.csv_path, "reps": args.reps, "hints": hints,
                "windows": windows,
                "host_fs_per_core": host_fs, "host_ncore": nhost,
                "host_cpus_spec": args.host_cpus,
                "host_target": args.host_target, "label": args.label or "main",
                "warmup_s": WARMUP_S, "bg_ms": args.bg_ms,
                "uncore_pinned": bool(args.pin_uncore), "arms": []}

    def save():
        with open(os.path.join(out_dir, "run_manifest.json"), "w") as f:
            json.dump(manifest, f, indent=2)
            f.write("\n")

    lab = ("." + args.label) if args.label else ""

    def cell(hint, w, mode, arm, rep, host_f=0, bg=None):
        case = ("dev%s.%s.%s.%dK.%s" % (lab, hint, mode, w // KiB, arm)
                if arm == "solo" else
                "dev%s.%s.%s.%dK.co%dK" % (lab, hint, mode, w // KiB, host_f // KiB))
        tag = "%s__rep%d" % (sanitize(case), rep)
        log = os.path.join(raw_dir, tag + ".log")
        notes = ("exp=B;label=%s;hint=%s;mode=%s;window=%d;arm=%s;rep=%d;hostF=%d;"
                 "hostcpus=%s;hosttgt=%s"
                 % (args.label or "main", hint, mode, w, arm, rep, host_f,
                    args.host_cpus, args.host_target))
        rc, t0, t1 = run_fg(dev_argv(args, hint, w, mode, case, tag, notes), log)
        ov = 1.0
        if bg is not None:
            ov = overlap_fraction(t0, t1, bg["t0"],
                                  bg["exit_t"] if bg["exit_t"] is not None
                                  else time.time() + 1e6)
        print("[dev_victim] %-30s rep%d rc=%-3d %5.1fs%s"
              % (case, rep, rc, t1 - t0,
                 "" if ov >= 0.999 else "  OVERLAP %.2f - PARTIAL" % ov))
        return {"case": case, "hint": hint, "window": w, "mode": mode, "arm": arm,
                "rep": rep, "host_f": host_f, "rc": rc, "t0": t0, "t1": t1,
                "overlap": round(ov, 4), "log": os.path.relpath(log, out_dir)}

    t_start = time.time()
    try:
        for rep in range(1, args.reps + 1):
            for hint in hints:
                # Alternate the ladder direction per rep. A fixed low->high order
                # lets slow drift land monotonically along the x axis and read as
                # a working-set effect.
                wl = windows if rep % 2 else list(reversed(windows))
                for w in wl:
                    # SOLO first on odd reps, CO first on even ones, for the same
                    # reason.
                    arms = ["solo"] + ["co%d" % f for f in host_fs]
                    if rep % 2 == 0:
                        arms = list(reversed(arms))
                    for arm in arms:
                        if arm == "solo":
                            for mode in ("bw", "lat"):
                                manifest["arms"].append(cell(hint, w, mode, "solo", rep))
                                save()
                            continue
                        host_f = int(arm[2:])
                        bg_tag = "bg__%s_%dK_h%dK__rep%d" % (hint, w // KiB,
                                                             host_f // KiB, rep)
                        bg_log = os.path.join(raw_dir, bg_tag + ".log")
                        bg = start_bg(
                            host_argv(args, host_f,
                                      "host.private_%dK.bg" % (host_f // KiB),
                                      bg_tag,
                                      "exp=B;role=antagonist;hint=%s;window=%d;"
                                      "rep=%d;hostF=%d" % (hint, w, rep, host_f)),
                            bg_log)
                        time.sleep(WARMUP_S)
                        for mode in ("bw", "lat"):
                            manifest["arms"].append(
                                cell(hint, w, mode, "co", rep, host_f, bg))
                            save()
                        bg_rc, bg_t1, killed = stop_bg(bg, bg_log)
                        # A background run that failed produced no pressure at
                        # all, so the "co" cells it wrapped are second solo
                        # measurements wearing a co label.
                        for a in manifest["arms"][-2:]:
                            a["bg_rc"] = bg_rc
                            a["bg_killed"] = int(killed)
                            a["overlap"] = 0.0 if bg_rc != 0 else round(
                                overlap_fraction(a["t0"], a["t1"], bg["t0"], bg_t1), 4)
                        save()
    finally:
        if args.pin_uncore:
            pin_uncore(False)

    manifest["finished_utc"] = utc_now_iso()
    manifest["wall_seconds"] = round(time.time() - t_start, 1)
    save()
    print("[dev_victim] done in %.0f s -> %s" % (time.time() - t_start, out_dir))
    summarize(args.csv_path, out_dir)
    return 0


def med(vals):
    s = sorted(vals)
    n = len(s)
    return None if not n else (s[n // 2] if n % 2 else 0.5 * (s[n // 2 - 1] + s[n // 2]))


def summarize(csv_path, out_dir):
    """solo vs co per (hint, mode, window), as a RATIO.  The ratio is the
    instrument: it divides out the small-window requeue artifact that both arms
    share, which the absolute rate does not."""
    if not os.path.exists(csv_path):
        print("[dev_victim] no CSV produced")
        return
    by, dropped = {}, []
    for r in parse_bw_csv(csv_path):
        case = r.get("case", "")
        if not case.startswith("dev"):
            continue
        kv = r.get("notes_kv", {})
        mops = r.get("complete_mops")
        err = kv.get("err")
        if mops is None or err not in (None, "", "0") or mops <= 0:
            dropped.append((case, err, mops))
            continue
        try:
            key = (kv["hint"], kv["mode"], int(kv["window"]), kv["arm"],
                   int(kv.get("hostF", 0)))
        except (KeyError, ValueError):
            continue
        by.setdefault(key, []).append(mops)

    hostfs = sorted({k[4] for k in by if k[3] == "co"})
    head = ("hint    mode  window   solo_rate" +
            "".join("   co_%-4dK    ratio" % (f // KiB) for f in hostfs))
    lines = [head,
             "# rate = complete_mops (hardware frame). For mode=lat, the"
             " per-op latency is 1000/rate ns.",
             "# ratio = co / solo at the same window: < 1 means the host"
             " antagonist slowed the device down."]
    for hint in sorted({k[0] for k in by}):
        for mode in ("bw", "lat"):
            for w in sorted({k[2] for k in by if k[0] == hint and k[1] == mode}):
                ms = med(by.get((hint, mode, w, "solo", 0), []))
                if ms is None:
                    continue
                row = "%-7s %-5s %6dK %9.2f" % (hint, mode, w // KiB, ms)
                for f in hostfs:
                    mc = med(by.get((hint, mode, w, "co", f), []))
                    row += ("       -        -" if mc is None
                            else " %9.2f %8.4f" % (mc, mc / ms))
                lines.append(row)
    text = "\n".join(lines)
    print("\n" + text)
    with open(os.path.join(out_dir, "summary.txt"), "w") as f:
        f.write(text + "\n")
        if dropped:
            f.write("\nDROPPED FAILED CELLS (excluded from every median above):\n")
            for case, err, mops in dropped:
                f.write("  %-32s err=%s complete_mops=%s\n" % (case, err, mops))


if __name__ == "__main__":
    sys.exit(main())
