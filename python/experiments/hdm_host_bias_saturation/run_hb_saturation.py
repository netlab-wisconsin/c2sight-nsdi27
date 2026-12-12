#!/usr/bin/env python3
"""run_hb_saturation.py — drive the HDM host-bias saturation campaign.

Design spec:   doc/specs/2026-09-08-hdm-host-bias-saturation-ds.zh.md
Results owner: doc/opened_issues/hdm_host_bias_saturation/
Figure:        doc/writing/plots/_archive/host_bias/saturation/
Actor:         bin/bw_run  (this experiment writes no C actor of its own)

WHAT THIS OWNS AND WHAT bw_run OWNS. bw_run measures ONE cell and appends one
row to its own CSV; it has no run-artifact wrapper. This script is that
wrapper: it takes the box-wide rig lock, brackets the hardware prefetchers,
records a manifest, walks the matrix in a recorded order, tees every cell's
stdout to raw/, and then calls the reducer. Nothing about the measurement
itself lives here -- the matrix is hb_plan.py and the numbers are bw_run's.

    log/hdm_host_bias_saturation/<stamp>/
        manifest.json   git sha, argv, every resolved option, the PA/bias
                        proof, the topology, the as-found MSR 0x1a4
        bw.csv          bw_run's own rows, verbatim and un-reduced
        raw/<case>.p<rep>.log   one cell's whole stdout+stderr
        summary.csv     the ds §7 frozen schema, one row per (cell, rep)
        report.txt      the gate verdicts and the headline table

WHY THE PREFETCHERS ARE OFF, GLOBALLY. Every sequential-access bandwidth
number in this repo is taken with MSR 0x1a4 = as-found | 0x2f, restored to the
as-found value afterwards (this host reads back 0x20, so a restore to 0x0
would ENABLE the AMP prefetcher and change the machine). The bracket is taken
HERE rather than per process because the campaign spawns one bw_run per cell
and a per-process bracket would make each of them read 0x2f as its own
as-found value.

SAFETY (ds §9). Read-only host bias throughout: no --device-bias, no
d__hdm_db, no risk override, no reset ladder on a hang. The HDM target bit is
DERIVED by bw_run from the buffer's verified physical location and is never
declared here -- misdriving it wedges the DCOH MSHR and only a power cycle
recovers it. A cell that times out stops the campaign and leaves the machine
as it is, for a human to look at.
"""

import argparse
import datetime
import fcntl
import json
import os
import re
import shlex
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", ""))
from lib.prefetch_msr import PrefetchBracket            # noqa: E402
from experiments.hdm_host_bias_saturation import hb_plan as P   # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
BW_RUN = os.path.join(REPO, "bin", "bw_run")
LOGDIR = os.path.join(REPO, "log", "hdm_host_bias_saturation")
# The SHARED, box-wide rig lock. Its exclusion is the flock, NOT its content:
# every campaign driver in this repo appends a line and nothing truncates it,
# so a non-empty file means "a campaign ran here once", which is true forever.
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")
BDF = "0000:bd:00.1"

# `comm` is 15 bytes, so every name here is <= 15 characters or it matches
# nothing and the tenant check silently becomes a no-op.
RIG_BINS = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|walker_probe"
    r"|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr"
    r"|hitme_s1_batch_|hitme_bwlat_pro|cha_imc_bottlen|imc_pa_map_prob"
    r"|dram_bwlat_prob|dram_rw_bwlat_p|rsf_ws_bwlat_pr|osb_upi_bwlat_p)$")


def die(msg):
    print("REFUSED: " + msg if not msg.startswith("REFUSED") else msg,
          file=sys.stderr)
    sys.exit(1)


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


# ------------------------------------------------------------------ #
# preflight                                                           #
# ------------------------------------------------------------------ #

def tenants():
    out = sh(["ps", "-eo", "pid,comm"]).stdout.splitlines()
    return [l.strip() for l in out[1:]
            if RIG_BINS.match(l.strip().split(None, 1)[-1])]


def take_rig_lock(stamp):
    """Take the box-wide flock and LEAK the fd, so the kernel holds it for the
    life of the process and releases it even on SIGKILL."""
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)
    # O_APPEND: this file is a shared append-only log another session may be
    # writing. A bare O_RDWR leaves the offset at 0 and the note lands on top
    # of somebody else's first line.
    fd = os.open(RIGLOCK, os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        die("another campaign holds the box-wide rig lock %s\n  %s"
            % (RIGLOCK, open(RIGLOCK).read().strip()))
    prev = open(RIGLOCK).read().strip()
    if prev:
        print("[rig] %s carries %d line(s) of history and its flock was FREE "
              "-- a finished campaign, not a holder. Last line:\n      %s"
              % (RIGLOCK, len(prev.splitlines()), prev.splitlines()[-1]),
              flush=True)
    os.write(fd, ("claude hdm_host_bias_saturation: run=%s, %s\n"
                  % (stamp, datetime.datetime.now(
                      datetime.timezone.utc).isoformat())).encode())
    return fd


def enable_bar(bdf):
    """PCIe COMMAND Memory-Space + Bus-Master, or every MMIO silently fails."""
    cur = sh(["setpci", "-s", bdf, "COMMAND"]).stdout.strip()
    if not cur:
        die("cannot read PCIe COMMAND for %s (is the BDF right? need root?)" % bdf)
    if int(cur, 16) & 0x6 != 0x6:
        sh(["setpci", "-s", bdf, "COMMAND=0x006"])
    return sh(["setpci", "-s", bdf, "COMMAND"]).stdout.strip()


def topology():
    """The CPU/NUMA map, recorded rather than assumed (ds §3)."""
    out = {}
    out["numactl"] = sh(["numactl", "-H"]).stdout
    for key, path in (("l2_bytes",
                       "/sys/devices/system/cpu/cpu0/cache/index2/size"),
                      ("online", "/sys/devices/system/cpu/online")):
        try:
            out[key] = open(path).read().strip()
        except OSError:
            out[key] = None
    sib = {}
    for c in P.HOLDERS["RS"] + P.HOLDERS["LS"] + P.READERS + [P.CONDUCTOR]:
        try:
            sib[c] = open("/sys/devices/system/cpu/cpu%d/topology/"
                          "thread_siblings_list" % c).read().strip()
        except OSError:
            pass
    out["thread_siblings"] = sib
    return out


def uncore_clock():
    """MSR 0x620 -- the uncore ratio limits. Recorded, never set: a run whose
    uncore clock moved is not comparable to one whose did not."""
    r = sh(["rdmsr", "-p", "0", "0x620"])
    return r.stdout.strip() or None


def git_state():
    sha = sh(["git", "-C", REPO, "rev-parse", "HEAD"]).stdout.strip()
    dirty = sh(["git", "-C", REPO, "status", "--porcelain"]).stdout.strip()
    return sha, bool(dirty)


# ------------------------------------------------------------------ #
# running one cell                                                    #
# ------------------------------------------------------------------ #

def parse_notes(stdout):
    """The `notes : k=v;k=v` line of a bw_run report, as a dict.

    Absent keys stay ABSENT, never 0: bw_run prints a channel's counters only
    when that channel offered anything, so a read row has no aw_* keys at all
    and the caller has to decide what missing means for its column."""
    for line in stdout.splitlines():
        s = line.strip()
        if not s.startswith("notes"):
            continue
        _, _, body = s.partition(":")
        out = {}
        for kv in body.strip().split(";"):
            if "=" in kv:
                k, _, v = kv.partition("=")
                out[k.strip()] = v.strip()
        return out
    return {}


def run_cell(c, rep, outdir, bdf, timeout_s, rounds, warmup_ms, dry=False):
    """One bw_run. Returns (notes dict, rc, log path, seconds elapsed)."""
    cid = P.case_id(c)
    logp = os.path.join(outdir, "raw", "%s.p%d.log" % (cid, rep))
    csvp = os.path.join(outdir, "bw.csv")
    cmd = P.build_cmd(c, csvp, bdf, binary=BW_RUN, rounds=rounds,
                      warmup_ms=warmup_ms)
    cmd += ["--tag", "hb_sat.rep%d" % rep]
    if dry:
        print(shlex.join(cmd))
        return None, 0, logp, 0.0

    t0 = time.time()
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True,
                              timeout=timeout_s)
        rc, so, se = proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as e:
        rc, so, se = -9, (e.stdout or ""), (e.stderr or "") + "\nTIMEOUT\n"
        if isinstance(so, bytes):
            so = so.decode(errors="replace")
        if isinstance(se, bytes):
            se = se.decode(errors="replace")
    dt = time.time() - t0
    with open(logp, "w") as f:
        f.write(" ".join(shlex.quote(x) for x in cmd) + "\n\n")
        f.write(so)
        f.write("\n---- stderr ----\n")
        f.write(se)
    return parse_notes(so), rc, logp, dt


# ------------------------------------------------------------------ #
# main                                                                #
# ------------------------------------------------------------------ #

def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--phase", default="main",
                    help="comma-separated: " + ",".join(P.PHASES) + ",all")
    ap.add_argument("--reps", type=int, default=P.REPS)
    ap.add_argument("--rounds", type=int, default=P.ROUNDS)
    ap.add_argument("--warmup-ms", type=int, default=P.WARMUP_MS)
    ap.add_argument("--bdf", default=BDF)
    ap.add_argument("--timeout-s", type=float, default=300.0)
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--allow-tenants", action="store_true",
                    help="run even with another rig binary alive (debug only)")
    a = ap.parse_args()

    names = list(P.PHASES) if a.phase == "all" else a.phase.split(",")
    for n in names:
        if n not in P.PHASES:
            die("unknown phase %r; have %s" % (n, ",".join(P.PHASES)))
    cells = []
    for n in names:
        cells.extend(P.PHASES[n]())

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    outdir = a.out_dir or os.path.join(LOGDIR, stamp)

    if a.dry_run:
        for rep in range(1, a.reps + 1):
            for c in P.order_cells(cells, rep):
                run_cell(c, rep, outdir, a.bdf, a.timeout_s, a.rounds,
                         a.warmup_ms, dry=True)
        print("\n[dry-run] %d cells x %d reps = %d invocations"
              % (len(cells), a.reps, len(cells) * a.reps))
        return 0

    if os.geteuid() != 0:
        die("needs root (MMIO via sysfs resourceN, /dev/cpu/*/msr, mlock)")
    if not os.path.exists(BW_RUN):
        die("%s is missing -- run `make bw_run`" % BW_RUN)
    t = tenants()
    if t and not a.allow_tenants:
        die("another rig binary is alive; it owns the FPGA and/or the CHA "
            "PMON:\n  " + "\n  ".join(t))

    os.makedirs(os.path.join(outdir, "raw"), exist_ok=True)
    # APPENDING A PHASE TO AN EXISTING RUN MERGES, IT DOES NOT REPLACE.
    # `--out-dir <an existing run>` is how a follow-up control joins the run it
    # controls for, and the first version of this script overwrote that run's
    # results.json and manifest.json with the new phase's alone -- 546 rows
    # replaced by 24, with bw.csv (which is appended) the only survivor. The
    # merge is by (case_id, rep): a re-run of the same cell replaces its own
    # row and nothing else.
    prior = []
    prior_path = os.path.join(outdir, "results.json")
    if os.path.exists(prior_path):
        try:
            prior = json.load(open(prior_path))
        except (ValueError, OSError) as e:
            die("%s exists but cannot be read (%s). Refusing to overwrite a "
                "run whose results cannot be merged." % (prior_path, e))
        print("[run] merging into %d existing row(s) in %s"
              % (len(prior), os.path.relpath(prior_path, REPO)), flush=True)
    prior_manifest = {}
    man_path = os.path.join(outdir, "manifest.json")
    if os.path.exists(man_path):
        try:
            prior_manifest = json.load(open(man_path))
        except (ValueError, OSError):
            prior_manifest = {}
    rig_fd = take_rig_lock(stamp)                       # leaked on purpose
    pf = PrefetchBracket()
    as_found = pf.read_all()
    if any(v & 0x2F == 0x2F for v in as_found.values()):
        die("MSR 0x1a4 already reads 0x2f on some core -- a killed run left "
            "the prefetchers off. Restore before measuring:\n"
            "  for c in $(seq 0 127); do sudo wrmsr -p $c 0x1a4 0x20; done")

    sha, dirty = git_state()
    manifest = {
        "experiment": "hdm_host_bias_saturation",
        "design_spec": "doc/specs/2026-09-08-hdm-host-bias-saturation-ds.zh.md",
        "schema_version": P.SCHEMA_VERSION,
        "stamp": stamp, "out_dir": os.path.relpath(outdir, REPO),
        "git_sha": sha, "git_dirty": dirty,
        "argv": sys.argv,
        "resolved": {"phases": names, "reps": a.reps, "rounds": a.rounds,
                     "warmup_ms": a.warmup_ms, "bdf": a.bdf,
                     "timeout_s": a.timeout_s,
                     "window_bytes": P.WINDOW_BYTES, "ws_bytes": P.WS_BYTES,
                     "hp": P.HP, "holders": P.HOLDERS, "readers": P.READERS,
                     "conductor_cpu": P.CONDUCTOR,
                     "thread_ladder": list(P.THREAD_LADDER),
                     "rate_ladder": list(P.RATE_LADDER),
                     "order_seed": 20260908,
                     "bias": "host (d2h_bypass=0); --device-bias NEVER set"},
        "bw_run_sha256": sh(["sha256sum", BW_RUN]).stdout.split()[0],
        "msr_1a4_before_run": pf.summary(),
        "msr_1a4_per_cpu": {str(k): "0x%x" % v for k, v in as_found.items()},
        "msr_620_uncore": uncore_clock(),
        "pci_command_after_enable": enable_bar(a.bdf),
        "topology": topology(),
        "cells": [dict(c, case_id=P.case_id(c)) for c in cells],
        "started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    }
    if prior_manifest:
        # Keep the run's history: every phase it has carried, every cell it has
        # measured, and the FIRST start time. A manifest that named only the
        # last phase would misdescribe the summary.csv beside it.
        manifest["phases_history"] = (
            prior_manifest.get("phases_history",
                               [prior_manifest["resolved"]["phases"]])
            + [names])
        manifest["argv_history"] = (prior_manifest.get("argv_history",
                                                       [prior_manifest["argv"]])
                                    + [sys.argv])
        manifest["started_utc"] = prior_manifest.get("started_utc",
                                                     manifest["started_utc"])
        seen = {c["case_id"] for c in manifest["cells"]}
        manifest["cells"] = manifest["cells"] + [
            c for c in prior_manifest.get("cells", [])
            if c["case_id"] not in seen]
    with open(man_path, "w") as f:
        json.dump(manifest, f, indent=2)
    print("[run] %s  %d cells x %d reps" % (outdir, len(cells), a.reps),
          flush=True)

    pf.dirty = True          # a bw_run of ours may write 0x1a4 from here on
    pf.arm()
    results, failed = [], []
    try:
        n_done = 0
        total = len(cells) * a.reps
        for rep in range(1, a.reps + 1):
            for c in P.order_cells(cells, rep):
                notes, rc, logp, dt = run_cell(c, rep, outdir, a.bdf,
                                               a.timeout_s, a.rounds,
                                               a.warmup_ms)
                n_done += 1
                cid = P.case_id(c)
                gbs = notes.get("rep_wall_gbs", "?") if notes else "?"
                print("  [%3d/%3d] %-38s rep%d rc=%d %5.1fs  wall_gbs=%s"
                      % (n_done, total, cid, rep, rc, dt, gbs), flush=True)
                results.append({"cell": c, "rep": rep, "rc": rc,
                                "notes": notes or {}, "log": logp,
                                "elapsed_s": dt})
                if rc != 0:
                    failed.append((cid, rep, rc))
                    # ds §9: a hang or a hardware failure STOPS the run and
                    # leaves the machine alone. No automatic reset ladder --
                    # a wedged DCOH must be looked at, not driven over.
                    if rc in (-9,) or rc >= 3:
                        print("[stop] %s rep%d returned %d -- stopping the "
                              "campaign and leaving the machine as it is; "
                              "see %s" % (cid, rep, rc, logp), file=sys.stderr)
                        raise KeyboardInterrupt
    except KeyboardInterrupt:
        print("[run] interrupted", file=sys.stderr)
    finally:
        pf.restore()
        bad = pf.verify()
        manifest["msr_1a4_restore_bad"] = {str(k): v for k, v in bad.items()}
        manifest["finished_utc"] = datetime.datetime.now(
            datetime.timezone.utc).isoformat()
        manifest["cells_run"] = len(results)
        manifest["cells_failed"] = failed
        with open(os.path.join(outdir, "manifest.json"), "w") as f:
            json.dump(manifest, f, indent=2)
        if bad:
            print("[warn] MSR 0x1a4 did not restore on %d cpu(s): %s"
                  % (len(bad), bad), file=sys.stderr)

    fresh = {(r["cell"]["actor"] + P.case_id(r["cell"]), r["rep"])
             for r in results}
    merged = results + [r for r in prior
                        if (r["cell"]["actor"] + P.case_id(r["cell"]),
                            r["rep"]) not in fresh]
    with open(os.path.join(outdir, "results.json"), "w") as f:
        json.dump(merged, f, indent=2)
    if prior:
        print("[run] results.json now holds %d row(s) (%d new, %d kept)"
              % (len(merged), len(results), len(merged) - len(results)))
    print("[run] %d cells done, %d failed" % (len(results), len(failed)))

    red = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                       "reduce_hb_saturation.py")
    r = sh([sys.executable, red, "--run-dir", outdir])
    sys.stdout.write(r.stdout)
    sys.stderr.write(r.stderr)
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
