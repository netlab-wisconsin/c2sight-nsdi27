#!/usr/bin/env python3
"""Drive the fixed-rate host_ws_knee campaign: A0 -> A1 -> A1b -> A2 -> A3 [-> A4].

Design spec:    doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md (§4.1, §5.1, §7.1, §9)
Execution plan: doc/specs/2026-09-11-fixed-rate-ws-rerun-plan.zh.md Task A-4
Results owner:  doc/opened_issues/fixed_rate_ws_rerun/README.md (Part A)

WHAT THIS FILE OWNS. bin/host_ws_knee_probe owns one ladder: its cells, its
result.csv and its manifest. This script owns the campaign around the five
(six with --with-chapmon) ladders:

  the rig       REFUSES unless the box-wide flock is free AND no probe or
                campaign driver is alive. Liveness is read from
                /proc/<pid>/cmdline and /proc/<pid>/exe, never from `ps` comm,
                which truncates to 15 bytes. The flock is held, O_APPEND, for
                the whole campaign.
  the MSR       0x1a4 is read AS FOUND and anything but 0x20 is REFUSED (spec
                §9.2): a leaked 0x2f would turn the "prefetch on" bridge
                ladder into a prefetch-off one with nothing reporting it. It
                is read again BEFORE EVERY STEP -- a leak is put back to 0x20
                and recorded, and a leak that cannot be put back is REFUSED --
                and after every step, and put back at the end.  The per-step
                check exists because the first campaign
                (log/sf_cliff_two_sided/20260911_060418_paced) had only the
                start and end checks: A0's exit left 0x2f behind, and A1, the
                prefetch-ON bridge, silently ran with the prefetchers off.
  the device    arms the BAR (setpci COMMAND=0x006) and records both
                TGEN_PW_WSTRB banks. A bank that is not all-ones is REFUSED.
                The spec's "soft reset once, then refuse" cannot work: the
                mask SURVIVES a soft reset (fpga_spec §4.14.3), so restoring
                it is left to the operator.
  admission     after A0, every rate must satisfy R/64 <= 0.80 x worker_floor
                or the campaign stops (spec §4.1). R is NEVER lowered here.
  the witness   after A0, the campaign also stops if BOTH H2D counters read 0
                in every A0 co cell. A live witness never reads 0 over a whole
                cell; the second campaign
                (log/sf_cliff_two_sided/20260911_065649_paced) lost every H2D
                column that way, and nothing else reported it.
  saturated     decided OFFLINE against A1b at the same W (spec §5.1) and
                written into the paced runs' result.csv; the probe's copy
                stays as raw/result.csv.asrun.
  the analyzer  plot_host_ws_knee.py per run, as $SUDO_USER (root cannot
                import the --user matplotlib). Its checks are copied into
                campaign.json. Check 12 (A1's knee band) only WARNS.

THE PAGE POLICY (spec rev 4). Every step gets --host-page 4k by default: the
antagonist on 4 KiB pages faulted in a seeded random order. With the pre-rev-4
2 MiB pages each core's first 2 MiB is one page, and the measured CHA hash sends
one SF set of one 2 MiB page to only 16 of the 32 slices, so the ladder's knee
followed how the hugepage pool happened to be laid out (runs of 2026-09-11:
onset 1.75 MiB/core; 2026-08-14: 3.5). --host-page 2m reproduces the old
construction. sf_pair_occupancy.py reads each step's page table afterwards.

THE ADMISSION CERTIFICATE reaches each paced run's manifest.json by a
post-run MERGE done here -- the probe has no --admission-json flag. The
probe's own manifest is kept as raw/manifest.json.asrun.

    sudo python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_paced.py \\
        --bdf 0000:bd:00.1 --rates 192,96 --with-chapmon
    python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_paced.py --dry-run
"""

import argparse
import csv
import fcntl
import json
import os
import re
import shutil
import signal
import statistics
import subprocess
import sys
import time
from datetime import datetime, timezone

HERE = os.path.dirname(os.path.abspath(__file__))
# .../python/experiments/sf_cliff_two_sided/<this> -> the repo is three up.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
PROBE = os.path.join(REPO, "bin", "host_ws_knee_probe")
PW_PROBE = os.path.join(REPO, "bin", "tgen_pw_probe")
ANALYZER = os.path.join(HERE, "plot_host_ws_knee.py")
LOGDIR = os.path.join(REPO, "log", "sf_cliff_two_sided")
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")

SPEC = "doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md"
MSR_1A4_EXPECT = 0x20          # this host's as-found (root CLAUDE.md)
WSTRB_FULL = 0xFFFFFFFFFFFFFFFF
NTHREADS = 64                  # the probe refuses anything but 32 x 2 SMT
ADMIT_FRAC = 0.80              # spec §4.1: R/64 <= 0.80 x worker_floor
SAT_FRAC = 1.10                # spec §5.1: A1b min-worker <= 1.10 x this cell
KNEE_BAND_MIB = (3.5, 3.75)    # spec §5.1 check 12, the 2026-08-14 band

# The 2026-08-14 run's argv, VERBATIM and in order
# (log/sf_cliff_two_sided/20260814_023231/D_host_ws_knee/manifest.json),
# minus --bdf (set per campaign) and --out-dir (set per run). Only the new
# flags are appended after it, so a diff against that manifest shows exactly
# what this campaign changed.
BASE_ARGS = ["--host-socket", "1", "--host-ws-start", "1M",
             "--host-ws-end", "4M", "--host-ws-step", "256K",
             "--host-max-ws-per-core", "4M",
             "--host-range-policy", "per_core_shared_by_smt_even_odd_lines",
             "--host-warmup-s", "7", "--device-target", "dram:1",
             "--device-hint", "shared", "--device-window", "256K",
             "--m-lat", "512", "--m-bw", "16384", "--reps", "5",
             "--pin-uncore", "--h2d-witness", "auto"]


def fnum(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return float("nan")


# ---- the frozen order (spec §4.1) -----------------------------------------

def steps(rates, with_chapmon):
    """The campaign, in the order spec §4.1 freezes. @rates = [main, half]."""
    r_main, r_half = rates
    ladder = ("1M", "4M")
    out = [
        dict(name="A0_calib", rate=-1.0, prefetch="off", ws=("4M", "4M"),
             reps=3, chapmon=False, role="calib"),
        dict(name="A1_unpaced_pf_on", rate=-1.0, prefetch="on", ws=ladder,
             reps=5, chapmon=False, role="bridge"),
        dict(name="A1b_unpaced_pf_off", rate=-1.0, prefetch="off", ws=ladder,
             reps=5, chapmon=False, role="unpaced_ctrl"),
        dict(name="A2_paced_r%g" % r_main, rate=r_main, prefetch="off",
             ws=ladder, reps=5, chapmon=False, role="main"),
        dict(name="A3_paced_r%g" % r_half, rate=r_half, prefetch="off",
             ws=ladder, reps=5, chapmon=False, role="half_rate"),
    ]
    if with_chapmon:
        out.append(dict(name="A4_paced_r%g_chapmon" % r_main, rate=r_main,
                        prefetch="off", ws=ladder, reps=5, chapmon=True,
                        role="chapmon"))
    return out


def select_steps(plan, only):
    """--only: keep the steps whose name is `<prefix>_...` for a listed
    prefix ("A1" keeps A1_unpaced_pf_on, not A1b_...).  A paced step without
    A0 is REFUSED: its admission certificate comes from A0 (spec §4.1)."""
    keep = [k.strip() for k in only.split(",") if k.strip()]
    if not keep:
        return plan
    out = [st for st in plan
           if any(st["name"].startswith(k + "_") for k in keep)]
    if not out:
        raise SystemExit("REFUSED: --only %r selects no step" % only)
    if any(st["rate"] > 0 for st in out) and \
            not any(st["role"] == "calib" for st in out):
        raise SystemExit("REFUSED: --only %r runs a paced step without A0; "
                         "its admission comes from A0 (spec §4.1)" % only)
    return out


def argv_for(step, bdf, out_dir, page=None, seed=None):
    """The probe argv of one step. @page (spec rev 4) appends --host-page and
    --host-page-seed; without it the argv is the pre-rev-4 one, byte for byte."""
    a = [PROBE, "--bdf", bdf] + list(BASE_ARGS)

    def put(flag, val):
        a[a.index(flag) + 1] = val

    put("--host-ws-start", step["ws"][0])
    put("--host-ws-end", step["ws"][1])
    put("--reps", str(step["reps"]))
    a += ["--host-rate-gib-s",
          "-1" if step["rate"] < 0 else "%g" % step["rate"],
          "--host-prefetch", step["prefetch"]]
    if step["chapmon"]:
        a.append("--cha-pmon")
    if page:
        a += ["--host-page", page,
              "--host-page-seed", str(1 if seed is None else seed)]
    a += ["--out-dir", out_dir]
    return a


# ---- the verdicts that need more than one run ----------------------------

def admission(a0_rows, rates):
    """Spec §4.1. One certificate per rate; the campaign stops on any `ok`
    false. The floor is the median over A0's co cells of the SLOWEST worker's
    unpaced rate at the top of the ladder."""
    mins = [fnum(r["host_min_worker_gib_s"]) for r in a0_rows
            if r.get("arm") == "co" and r.get("rc") == "0"]
    mins = [m for m in mins if m == m and m > 0]
    if not mins:
        return None
    floor = statistics.median(mins)
    return [{"worker_floor_gib_s": floor, "n_cells": len(mins),
             "R_gib_s": float(R), "R_per_worker": R / float(NTHREADS),
             "admit_frac": ADMIT_FRAC,
             "rule": "R/64 <= 0.80 x worker_floor (%s §4.1)" % SPEC,
             "ok": bool(R / float(NTHREADS) <= ADMIT_FRAC * floor)}
            for R in rates]


def h2d_dead(rows):
    """True when the H2D witness counted NOTHING in any co cell of @rows.

    A live witness is never exactly 0 over a whole cell: even below the knee
    the background reads thousands (2026-09-11 run 1: ~3000 per cell at
    1.5 MiB/core, ~0.9 M per A0 cell at 4 MiB/core). Both counters at 0 in
    every co cell means the counters are not counting. Empty columns
    (--h2d-witness off, or the perf open failed) are not "dead": the probe
    already says so itself, and they are skipped here.
    """
    vals = [(r.get("h2d_cxldp", ""), r.get("h2d_cxlcm", ""))
            for r in rows if r.get("arm") == "co" and r.get("rc") == "0"]
    vals = [v for v in vals if v != ("", "")]
    return bool(vals) and all(fnum(a) == 0 and fnum(b) == 0 for a, b in vals)


def classify_saturated(rows, ctrl_rows):
    """Spec §5.1: a paced co cell with rate_ok == 0 is `saturated` when the
    unpaced prefetch-off ladder (A1b) at the same W could not do much better:
    median(A1b host_min_worker_gib_s) <= 1.10 x this cell's. Mutates @rows
    (dicts) and returns how many cells it marked."""
    ref = {}
    for r in ctrl_rows:
        if r.get("arm") == "co" and r.get("rc") == "0":
            v = fnum(r["host_min_worker_gib_s"])
            if v == v:
                ref.setdefault(int(r["host_ws_bytes"]), []).append(v)
    med = {w: statistics.median(v) for w, v in ref.items() if v}
    n = 0
    for r in rows:
        if r.get("arm") != "co" or r.get("rate_ok", "") != "0":
            continue
        m = med.get(int(r["host_ws_bytes"]))
        mine = fnum(r["host_min_worker_gib_s"])
        if m is not None and mine > 0 and m <= SAT_FRAC * mine:
            r["host_saturated"] = "1"
            n += 1
    return n


def knee_band_warning(knee_bytes):
    """Spec §5.1 check 12: A1 must reproduce the 2026-08-14 knee band. A
    miss WARNS (cross-boot fine structure does not reproduce, host_ws_knee.md
    §6.2) and never stops the campaign. Returns None when inside the band."""
    if knee_bytes is None:
        return "A1 has no latency knee (2026-08-14 band %s MiB/core)" % (
            KNEE_BAND_MIB,)
    k = knee_bytes / float(1 << 20)
    if KNEE_BAND_MIB[0] <= k <= KNEE_BAND_MIB[1]:
        return None
    return "A1 knee %.3f MiB/core is outside the 2026-08-14 band %s" % (
        k, KNEE_BAND_MIB)


# ---- CSV / manifest I/O ---------------------------------------------------

def read_rows(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def rewrite_saturated(run_dir, ctrl_rows):
    """Apply classify_saturated() to a paced run's result.csv in place,
    keeping the probe's file as raw/result.csv.asrun. Returns the count."""
    path = os.path.join(run_dir, "result.csv")
    with open(path, newline="") as f:
        rd = csv.DictReader(f)
        cols = rd.fieldnames
        rows = list(rd)
    n = classify_saturated(rows, ctrl_rows)
    if n:
        os.makedirs(os.path.join(run_dir, "raw"), exist_ok=True)
        shutil.copy2(path, os.path.join(run_dir, "raw", "result.csv.asrun"))
        with open(path, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=cols)
            w.writeheader()
            w.writerows(rows)
    return n


def merge_manifest(run_dir, extra):
    """Add @extra's keys to the run's manifest.json, keeping the probe's own
    file as raw/manifest.json.asrun."""
    path = os.path.join(run_dir, "manifest.json")
    with open(path) as f:
        m = json.load(f)
    keep = os.path.join(run_dir, "raw", "manifest.json.asrun")
    if not os.path.exists(keep):
        os.makedirs(os.path.dirname(keep), exist_ok=True)
        shutil.copy2(path, keep)
    m.update(extra)
    m["merged_by"] = "python/experiments/sf_cliff_two_sided/run_host_ws_knee_paced.py"
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(m, f, indent=2)
    os.replace(tmp, path)


def write_json(path, obj):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(obj, f, indent=2, default=str)
    os.replace(tmp, path)


# ---- the rig ----------------------------------------------------------------

def _ancestors():
    out, pid = set(), os.getpid()
    while pid > 1:
        out.add(pid)
        try:
            with open("/proc/%d/stat" % pid) as f:
                pid = int(f.read().rsplit(")", 1)[1].split()[1])
        except (OSError, ValueError, IndexError):
            break
    return out


RIG_EXE = re.compile(r"^(.*_probe|bw_run|coh_runner|tgen_.*)$")
RIG_DRIVER = re.compile(r"python/experiments/[^ ]+/run_[^ /]*\.py")


def tenants():
    """Every live process that owns the rig: a repo binary that drives the
    device or the PMON, or a campaign driver. This script's own ancestors
    (the sudo wrapper whose argv names this file) are skipped."""
    mine, hits = _ancestors(), []
    bindir = os.path.join(REPO, "bin") + os.sep
    for d in os.listdir("/proc"):
        if not d.isdigit() or int(d) in mine:
            continue
        try:
            with open("/proc/%s/cmdline" % d, "rb") as f:
                cmd = f.read().replace(b"\0", b" ").decode(errors="replace")
        except OSError:
            continue
        try:
            exe = os.readlink("/proc/%s/exe" % d)
        except OSError:
            exe = ""
        if exe.startswith(bindir) and RIG_EXE.match(os.path.basename(exe)):
            hits.append("%s %s" % (d, cmd.strip()))
        elif "CXLCacheCoherence/bin/" in cmd and re.search(
                r"CXLCacheCoherence/bin/(\S*_probe|bw_run|coh_runner)", cmd):
            hits.append("%s %s" % (d, cmd.strip()))
        elif RIG_DRIVER.search(cmd):
            hits.append("%s %s" % (d, cmd.strip()))
    return hits


def rdmsr_all(reg):
    out = subprocess.run(["rdmsr", "-a", reg], capture_output=True,
                         text=True).stdout
    return sorted({int(x, 16) for x in out.split() if x.strip()})


def pw_banks(bdf):
    p = subprocess.run([PW_PROBE, "--bdf", bdf], capture_output=True,
                       text=True)
    banks = {m.group(1): int(m.group(2), 16) for m in re.finditer(
        r"port (\d)\s*:\s*wstrb=0x([0-9a-fA-F]+)", p.stdout)}
    return p.returncode, p.stdout, banks


def chown_tree(path):
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if not uid:
        return
    uid, gid = int(uid), int(gid or uid)
    for root, dirs, files in os.walk(path):
        for n in dirs + files:
            try:
                os.chown(os.path.join(root, n), uid, gid)
            except OSError:
                pass
    try:
        os.chown(path, uid, gid)
    except OSError:
        pass


def run_analyzer(run_dir):
    cmd = [sys.executable, ANALYZER, "--csv", os.path.join(run_dir, "result.csv"),
           "--manifest", os.path.join(run_dir, "manifest.json")]
    user = os.environ.get("SUDO_USER")
    if user and os.geteuid() == 0:
        cmd = ["sudo", "-u", user, "-H"] + cmd
    p = subprocess.run(cmd, capture_output=True, text=True)
    try:
        with open(os.path.join(run_dir, "knee_report.json")) as f:
            rep = json.load(f)
    except (OSError, ValueError):
        rep = None
    return p.returncode, (p.stdout + p.stderr)[-4000:], rep


def run_probe(argv, log_path):
    """Run one ladder, tee its stdout, forward SIGINT/SIGTERM to it."""
    with open(log_path, "w") as lf:
        proc = subprocess.Popen(argv, cwd=REPO, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, bufsize=1)

        def fwd(signum, _frame):
            print("\n[campaign] signal %d -> probe pid %d" % (signum, proc.pid),
                  file=sys.stderr)
            try:
                proc.send_signal(signum)
            except ProcessLookupError:
                pass

        prev = {s: signal.signal(s, fwd) for s in (signal.SIGINT, signal.SIGTERM)}
        try:
            for line in proc.stdout:
                sys.stdout.write(line)
                lf.write(line)
            rc = proc.wait()
        finally:
            for s, h in prev.items():
                signal.signal(s, h)
    return rc


# ---- main -----------------------------------------------------------------

def parse_rates(s):
    v = [float(x) for x in s.split(",") if x.strip()]
    if len(v) != 2 or any(x <= 0 for x in v):
        raise SystemExit("REFUSED: --rates wants exactly two positive GiB/s "
                         "values, main then half-rate control (spec §4.1)")
    return v


def build_parser():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--rates", default="192,96",
                    help="main,half-rate offered rates in GiB/s aggregate "
                         "(spec §4.1; §11 item 1)")
    ap.add_argument("--with-chapmon", action="store_true",
                    help="append A4, the same main ladder with --cha-pmon")
    ap.add_argument("--host-page", choices=("4k", "2m"), default="4k",
                    help="antagonist page policy (spec rev 4): 4k = 4 KiB pages "
                         "in a seeded random fault order (default); 2m = the "
                         "pre-rev-4 2 MiB hugepages")
    ap.add_argument("--host-page-seed", type=int, default=1,
                    help="seed of the 4k fault order (default 1)")
    ap.add_argument("--stamp", default=None,
                    help="campaign directory stamp (default: local now)")
    ap.add_argument("--only", default="",
                    help="comma list of steps to run, by name prefix (A0, A1, "
                         "A1b, A2, A3, A4); a paced step needs A0 in the same "
                         "list, because its admission comes from A0")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the order and every argv; touches nothing")
    return ap


def main():
    a = build_parser().parse_args()
    rates = parse_rates(a.rates)
    stamp = a.stamp or time.strftime("%Y%m%d_%H%M%S")
    camp = os.path.join(LOGDIR, "%s_paced" % stamp)
    plan = select_steps(steps(rates, a.with_chapmon), a.only)

    if a.dry_run:
        print("[dry-run] campaign %s  (spec %s §4.1)" % (camp, SPEC))
        for st in plan:
            print("[dry-run] %-24s %s" % (
                st["name"], " ".join(argv_for(st, a.bdf,
                                              os.path.join(camp, st["name"]),
                                              a.host_page, a.host_page_seed))))
        print("[dry-run] admission after A0: R/64 <= %.2f x median(A0 "
              "host_min_worker_gib_s) for R in %s" % (ADMIT_FRAC, rates))
        return 0

    if os.geteuid() != 0:
        print("REFUSED: needs root (MSR, setpci, the probe). Re-run under "
              "sudo.", file=sys.stderr)
        return 1
    for p in (PROBE, PW_PROBE):
        if not os.path.exists(p):
            print("REFUSED: %s is not built" % p, file=sys.stderr)
            return 1

    # ---- the rig: flock first (a campaign between cells shows no probe),
    # then the /proc scan. Either one busy = REFUSED, never wait.
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)
    lock_fd = os.open(RIGLOCK, os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o664)
    try:
        fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        print("REFUSED: %s is held by another campaign" % RIGLOCK,
              file=sys.stderr)
        return 1
    busy = tenants()
    if busy:
        print("REFUSED: the rig is in use:\n  " + "\n  ".join(busy),
              file=sys.stderr)
        return 1
    os.write(lock_fd, ("%s host_ws_knee_paced %d\n" % (
        datetime.now(timezone.utc).isoformat(), os.getpid())).encode())

    os.makedirs(camp, exist_ok=True)
    cj_path = os.path.join(camp, "campaign.json")
    git = subprocess.run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
                         capture_output=True, text=True).stdout.strip()
    cj = {"spec": SPEC,
          "plan": "doc/specs/2026-09-11-fixed-rate-ws-rerun-plan.zh.md",
          "campaign_dir": camp, "git_sha": git, "argv": sys.argv,
          "bdf": a.bdf, "rates_gib_s": rates, "with_chapmon": a.with_chapmon,
          "host_page": a.host_page, "host_page_seed": a.host_page_seed,
          "started_utc": datetime.now(timezone.utc).isoformat(),
          "rig": {"lock": RIGLOCK, "proc_scan": busy},
          "steps": [], "warnings": [], "saturation": {}}

    def finish(rc):
        after = rdmsr_all("0x1a4")
        cj["msr_1a4_after"] = [hex(v) for v in after]
        if after != [MSR_1A4_EXPECT]:
            subprocess.run(["wrmsr", "-a", "0x1a4", hex(MSR_1A4_EXPECT)])
            cj["msr_1a4_restored_by_driver"] = [
                hex(v) for v in rdmsr_all("0x1a4")]
            cj["warnings"].append("0x1a4 was %s after the campaign; the "
                                  "driver restored the as-found 0x20"
                                  % cj["msr_1a4_after"])
        cj["uncore_0x620_after"] = {c: [hex(v) for v in rdmsr_cpu(c, "0x620")]
                                    for c in ("0", "32")}
        cj["finished_utc"] = datetime.now(timezone.utc).isoformat()
        cj["rc"] = rc
        write_json(cj_path, cj)
        chown_tree(camp)
        os.close(lock_fd)
        print("[campaign] rc=%d -> %s" % (rc, cj_path))
        return rc

    # ---- the MSR, as found (spec §9.2) ---------------------------------
    found = rdmsr_all("0x1a4")
    cj["msr_1a4_as_found"] = [hex(v) for v in found]
    cj["uncore_0x620_before"] = {c: [hex(v) for v in rdmsr_cpu(c, "0x620")]
                                 for c in ("0", "32")}
    if found != [MSR_1A4_EXPECT]:
        cj["refused"] = ("0x1a4 as found is %s, not 0x20 on every cpu. A "
                         "leaked 0x2f would make the prefetch-on bridge "
                         "ladder a prefetch-off one; restore it by hand "
                         "(wrmsr -a 0x1a4 0x20) and re-run." % cj["msr_1a4_as_found"])
        print("REFUSED: " + cj["refused"], file=sys.stderr)
        write_json(cj_path, cj)
        os.close(lock_fd)
        return 1

    # ---- the BAR and the sticky strobe bank (spec §9.3, §9.5) ------------
    subprocess.run(["setpci", "-s", a.bdf, "COMMAND=0x006"], check=False)
    cj["bar_command"] = subprocess.run(["setpci", "-s", a.bdf, "COMMAND"],
                                       capture_output=True,
                                       text=True).stdout.strip()
    rc_pw, out_pw, banks = pw_banks(a.bdf)
    cj["tgen_pw_probe"] = {"rc": rc_pw, "stdout": out_pw,
                           "wstrb": {p: hex(v) for p, v in banks.items()}}
    if rc_pw not in (0, 1):
        cj["refused"] = "bin/tgen_pw_probe exited %d" % rc_pw
    elif rc_pw == 0 and any(v != WSTRB_FULL for v in banks.values()):
        cj["refused"] = ("a TGEN_PW_WSTRB bank is not all-ones (%s). It "
                         "survives a soft reset (fpga_spec §4.14.3); restore "
                         "it before this campaign." % cj["tgen_pw_probe"]["wstrb"])
    if cj.get("refused"):
        print("REFUSED: " + cj["refused"], file=sys.stderr)
        return finish(1)

    rows_by = {}
    certs = None
    for st in plan:
        out_dir = os.path.join(camp, st["name"])
        argv = argv_for(st, a.bdf, out_dir, a.host_page, a.host_page_seed)
        rec = {"name": st["name"], "role": st["role"], "argv": argv,
               "rate_gib_s": st["rate"], "prefetch": st["prefetch"],
               "started_utc": datetime.now(timezone.utc).isoformat()}
        cj["steps"].append(rec)
        # The per-step MSR guard (see the module docstring for the campaign
        # that needed it).  A step must start from the as-found 0x20, above
        # all the prefetch-ON bridge, which never writes 0x1a4 itself.
        now = rdmsr_all("0x1a4")
        rec["msr_1a4_before_step"] = [hex(v) for v in now]
        if now != [MSR_1A4_EXPECT]:
            cj["warnings"].append(
                "%s: 0x1a4 was %s before the step (the previous probe leaked "
                "it); restored to 0x20" % (st["name"],
                                           rec["msr_1a4_before_step"]))
            subprocess.run(["wrmsr", "-a", "0x1a4", hex(MSR_1A4_EXPECT)])
            if rdmsr_all("0x1a4") != [MSR_1A4_EXPECT]:
                cj["refused"] = ("could not put 0x1a4 back to 0x20 before %s"
                                 % st["name"])
                print("REFUSED: " + cj["refused"], file=sys.stderr)
                return finish(1)
        write_json(cj_path, cj)
        print("[campaign] %s: %s" % (st["name"], " ".join(argv)))
        t0 = time.time()
        rc = run_probe(argv, os.path.join(camp, st["name"] + ".stdout.log"))
        rec.update(rc=rc, seconds=round(time.time() - t0, 1),
                   finished_utc=datetime.now(timezone.utc).isoformat(),
                   msr_1a4_after_step=[hex(v) for v in rdmsr_all("0x1a4")])
        if rc != 0:
            rec["note"] = "probe exited non-zero: the campaign stops here"
            print("[campaign] %s exited %d -- stopping" % (st["name"], rc),
                  file=sys.stderr)
            return finish(rc)
        rows_by[st["name"]] = read_rows(os.path.join(out_dir, "result.csv"))

        if st["role"] == "calib":
            certs = admission(rows_by[st["name"]], rates)
            cj["admission"] = certs
            if not certs or not all(c["ok"] for c in certs):
                cj["refused"] = ("admission failed: %s. R is NOT lowered "
                                 "automatically (spec §4.1); pick a new "
                                 "--rates." % certs)
                print("REFUSED: " + cj["refused"], file=sys.stderr)
                return finish(1)
            for c in certs:
                print("[admission] R=%g GiB/s needs %.3f/worker, floor %.3f "
                      "(0.8 x = %.3f): ok" % (c["R_gib_s"], c["R_per_worker"],
                                              c["worker_floor_gib_s"],
                                              ADMIT_FRAC * c["worker_floor_gib_s"]))
            if h2d_dead(rows_by[st["name"]]):
                cj["refused"] = ("the H2D witness read 0 on both counters in "
                                 "every A0 co cell, so it is not counting and "
                                 "every H2D column of this campaign would be "
                                 "void (check 6). Find what left the CXL "
                                 "PMON in that state before rerunning.")
                print("REFUSED: " + cj["refused"], file=sys.stderr)
                return finish(1)

        if st["rate"] > 0:
            ctrl = rows_by.get("A1b_unpaced_pf_off", [])
            n = rewrite_saturated(out_dir, ctrl)
            cj["saturation"][st["name"]] = {
                "n_rate_fail": sum(1 for r in rows_by[st["name"]]
                                   if r.get("arm") == "co"
                                   and r.get("rate_ok") == "0"),
                "n_saturated": n}
            cert = next(c for c in certs if c["R_gib_s"] == st["rate"])
            merge_manifest(out_dir, {"host_rate_admission": cert,
                                     "campaign_dir": camp})

        chown_tree(camp)
        arc, alog, rep = run_analyzer(out_dir)
        rec["analyzer_rc"] = arc
        rec["analyzer_tail"] = alog
        if rep:
            rec["knee_latency_bytes"] = rep.get("knee_latency_bytes")
            rec["knee_bw_bytes"] = rep.get("knee_bw_bytes")
            rec["valid_points"] = rep.get("valid_points")
            rec["checks"] = rep.get("checks")
            failed = [c["n"] for c in rep.get("checks", []) if not c["ok"]]
            rec["checks_failed"] = failed
            if failed and st["role"] != "calib":
                cj["warnings"].append("%s: sanity checks failed: %s"
                                      % (st["name"], failed))
        if st["role"] == "bridge":
            w = knee_band_warning(rep.get("knee_latency_bytes") if rep else None)
            rec["check_12"] = w or "ok"
            if w:
                cj["warnings"].append("check 12: " + w)
        write_json(cj_path, cj)

    return finish(0)


def rdmsr_cpu(cpu, reg):
    out = subprocess.run(["rdmsr", "-p", cpu, reg], capture_output=True,
                         text=True).stdout
    return [int(x, 16) for x in out.split() if x.strip()]


if __name__ == "__main__":
    sys.exit(main())
