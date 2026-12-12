#!/usr/bin/env python3
"""Drive an `rsf_ws_bwlat` campaign: take the rig, run one phase, reduce.

Design spec:    doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md (methodology authority)
Execution plan: doc/specs/2026-08-28-rsf-ws-bwlat-plan.zh.md Task 7
Results owner:  doc/opened_issues/rsf_ws_bwlat/README.md

WHAT THIS FILE OWNS. The C probe owns the matrix, the gates and the CSV. This
script owns everything around the run:

  the rig     The CHA PMON is a PROCESS SINGLETON, and plat_cha_program()
              rewrites all 64 boxes on BOTH sockets -- "I will read a different
              CHA" is not isolation. So this takes a flock on the shared rig
              lock, then waits for a clear window with no other probe in `ps`,
              and only then starts. Names in `ps -eo comm=` are truncated to
              15 bytes, which is why no full binary name appears in the
              pattern below: a full name matches NOTHING and the wait silently
              becomes a no-op that looks like it worked.
  the MSR     The prefetcher state (0x1a4) is recorded AS FOUND before the run
              and compared after. The probe restores it itself, on atexit and
              on SIGINT/SIGTERM; this is the outside witness that it did.

THE PHASE ORDER IS FROZEN (ds section 4.4) and this script enforces the one
dependency that matters: `--phase AC` REFUSES to start without `--from-b`,
because sweep A's rate is selected mechanically from sweep B by the rule in
ds section 4.3. Choosing it by hand -- or by looking at the curve -- is exactly
what that rule exists to forbid.

  Phase 0  -> B/read -> select lowrate/read -> A+C/read -> review
           -> B/write -> select lowrate/write -> A+C/write -> optional
              sequential three-anchor control

`--phase BR` is the 2026-08-29 queue-load patch's second queue arm: the same
six queue rows, each loaded against its OWN calibrated ceiling. It answers
H4-relative and nothing else. It is NOT a prerequisite of `--phase AC`, does
not replace `--phase B`, and never writes a `lowrate_selection.json` -- the
rate sweep A runs at stays B-common's mechanical choice.

`--phase F0` and `--phase F` are the 2026-09-11 fixed-rate rerun
(doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md section 4.2). F0 measures
the same-boot `balanced_unpaced` ceiling of `s0_hdm@32` (c_min) and
`s0_s0dram@32` (c_ctl). F sweeps all four paths with a `fixed` cell -- the
pool paced at ONE absolute --fixed-ops-s -- beside a `balanced_unpaced` twin
at every (path, ws, rep). `--phase F` REFUSES without --from-f0,
--fixed-ops-s and --fixed-role, and refuses a rate that fails its role's
rule against F0's ceilings (A: R <= 0.60 c_min; B: 1.50 c_min <= R <=
0.20 c_ctl). The rate is never lowered here. The certificate, and the
phase, are merged into the run's manifest.json after the probe exits (the
probe's own copy stays as raw/manifest.json.asrun).

This experiment is HOST-ONLY: it drives no traffic generator and opens no BAR,
so there is no `setpci` step here.
"""

import argparse
import csv
import fcntl
import json
import os
import re
import signal
import subprocess
import sys
import time
from datetime import datetime, timezone

# .../python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py -> the repo root is
# four levels up, not three.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
PROBE = os.path.join(REPO, "bin", "rsf_ws_bwlat_probe")
LOGDIR = os.path.join(REPO, "log", "rsf_ws_bwlat")
RIGLOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")

# `comm` is 15 bytes, so every alternative here is truncated to 15. A full
# binary name in this list matches nothing.
RIG_BINS = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|walker_probe"
    r"|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr"
    r"|hitme_s1_batch_|hitme_bwlat_pro|cha_imc_bottlen|imc_pa_map_prob"
    r"|dram_bwlat_prob|osb_upi_bwlat_|rsf_ws_bwlat_p|re_rsf_probe)$"
)

# The frozen construction. Every value is ds-mandated; the probe's own --help
# carries the reason for each.
COMMON = ["--pattern", "permute", "--reps", "5", "--dense-reps", "7"]

PHASE_ARGS = {
    "0":  ["--mode", "pilot", "--paths", "s0_hdm"],
    "B":  ["--mode", "queue"],
    "AC": ["--mode", "ac",
           "--paths", "s0_s0dram,s0_s1dram,s0_hdm,s1_hdm"],
    # ds rev 2 section 4.5: the shard-vs-CPU discriminator. It runs the
    # FREE-RUNNING diagnostic only, on the treatment path and the six rungs
    # around the crossing, and it publishes nothing -- its whole job is to say
    # whether the fast/slow fate follows the shard's addresses or the core.
    # If it follows the core, rev 2 must not be promoted at all.
    "D":  ["--mode", "ac", "--paths", "s0_hdm", "--ac-modes", "unpaced",
           "--ws-mb", "14,16,18,20,22,24"],
    # The 2026-08-29 queue-load patch's second queue arm. It sweeps the SAME
    # six queue rows as B, so --paths must not narrow them either; what
    # changes is that each row is loaded against its OWN ceiling. It never
    # selects a lowrate -- that stays B-common's job -- so it is NOT a
    # prerequisite of --phase AC and does not replace --phase B.
    "BR": ["--mode", "br"],
    # The 2026-09-11 fixed-rate rerun (spec fixed-rate-ws-rerun section 4.2).
    # F0 is the same-boot ceiling that admits F's rate; F is the main sweep:
    # one absolute offered rate for every path and working set, with the
    # balanced_unpaced twin that decides `saturated` in the reducer.
    # Both carry the Phase-0 frozen epoch-lead credit (spec 2026-09-11 §3.2:
    # "Phase 0 冻结的 ... epoch_group, epoch_lead_max"; ds rev 2 froze 32 / 1,
    # and the rev-2 AC formal run passed exactly these).  The probe's own
    # defaults are 4 / 2, so leaving them out would make every
    # balanced_unpaced ceiling and twin a DIFFERENT workload from the
    # published rev-2 bandwidth.
    "F0": ["--mode", "ac", "--paths", "s0_hdm,s0_s0dram",
           "--ac-modes", "balanced_unpaced", "--ws-mb", "32",
           "--epoch-group", "32", "--epoch-lead-max", "1"],
    "F":  ["--mode", "ac",
           "--paths", "s0_s0dram,s0_s1dram,s0_hdm,s1_hdm",
           "--ac-modes", "fixed,balanced_unpaced",
           "--epoch-group", "32", "--epoch-lead-max", "1"],
}

# --reps/--dense-reps for phase D. ds rev 2 section 4.5 asks for >= 10, which
# is what makes "the slow identity moved with the shard" a statement about a
# distribution rather than about one repetition.
D_REPS = ["--reps", "10", "--dense-reps", "10"]
# F0: five cells per ceiling (spec 2026-09-11 section 4.2). 32 MB is outside
# the dense band, so --dense-reps is only set for symmetry.
F0_REPS = ["--reps", "5", "--dense-reps", "5"]

# Spec 2026-09-11 section 4.2's admission rules, frozen.
F_CEIL_MIN = ("s0_hdm", 32)        # c_min: the smallest ceiling on the ladder
F_CEIL_CTL = ("s0_s0dram", 32)     # c_ctl: the control's ceiling
ROLE_A_MAX = 0.60                  # R_A <= 0.60 x c_min
ROLE_B_MIN = 1.50                  # R_B >= 1.50 x c_min
ROLE_B_CTL = 0.20                  # R_B <= 0.20 x c_ctl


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
    clear, waited = 0.0, 0.0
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


def uncore_limits():
    """The kernel's own view of the uncore ratio, per package.

    This is the witness that MSR 0x620 came back. It is read from
    intel_uncore_frequency rather than from the MSR because the same files
    also carry `initial_*` -- the as-found values -- which is what a run that
    dies without restoring has to be put back to. Nothing in this repo had
    ever recorded them, so when a SIGINT'd probe left the uncore pinned at
    2.3 GHz there was no record of what it had been.
    """
    base = "/sys/devices/system/cpu/intel_uncore_frequency"
    out = {}
    if not os.path.isdir(base):
        return out
    for pkg in sorted(os.listdir(base)):
        d = os.path.join(base, pkg)
        try:
            out[pkg] = {k: int(open(os.path.join(d, k + "_freq_khz")).read())
                        for k in ("initial_min", "initial_max", "min", "max")}
        except OSError:
            pass
    return out


def uncore_restore(before, verbose=True):
    """Put the uncore back to its as-found limits. Returns 1 if it had moved.

    The probe restores its own pin through plat_cha_close(); this is the
    OUTSIDE witness, and the last resort when the probe was killed hard
    enough to skip it.
    """
    moved = 0
    for pkg, v in uncore_limits().items():
        want_min = before.get(pkg, v)["initial_min"]
        want_max = before.get(pkg, v)["initial_max"]
        if v["min"] == want_min and v["max"] == want_max:
            continue
        moved = 1
        if verbose:
            print(f"WARNING: {pkg} uncore left at {v['min']}-{v['max']} kHz, "
                  f"restoring to {want_min}-{want_max}", file=sys.stderr)
        for k, val in (("max_freq_khz", want_max), ("min_freq_khz", want_min)):
            try:
                with open(f"/sys/devices/system/cpu/intel_uncore_frequency/"
                          f"{pkg}/{k}", "w") as f:
                    f.write(str(val))
            except OSError as e:
                print(f"  could not write {pkg}/{k}: {e}", file=sys.stderr)
    return moved


def run_id(phase, op, label):
    stamp = datetime.now(timezone.utc).strftime("%Y%m%d_%H%M%S")
    tag = {"0": "phase0", "B": "sweepB", "AC": "sweepAC",
           "D": "discrim", "BR": "sweepBR", "F0": "sweepF0",
           "F": "sweepF"}[phase]
    return f"{tag}_{op}_{stamp}" + (f"_{label}" if label else "")


def f0_ceilings(f0_dir):
    """{(path_id, ws_mb): row} from an F0 run's analysis/own_ceilings.csv."""
    path = os.path.join(f0_dir, "analysis", "own_ceilings.csv")
    if not os.path.isfile(path):
        raise SystemExit(
            f"REFUSED: {path} is missing. Reduce the F0 run first: the fixed "
            f"rate is admitted against ITS same-boot ceilings (spec "
            f"2026-09-11 section 4.2).")
    out = {}
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            try:
                out[(r["path_id"], int(float(r["ws_display_mb"])))] = r
            except (KeyError, ValueError):
                continue
    return out


def fixed_admission(f0_dir, rate_ops_s, role):
    """Spec 2026-09-11 section 4.2. Returns the certificate; `ok` False means
    the run is REFUSED and the operator picks a new rate -- never this script.

    A ceiling that the reducer refused (IQR/median > 0.05) counts as missing:
    a rate admitted against a number the machine did not hold still is not
    admitted at all.
    """
    cals = f0_ceilings(f0_dir)

    def ceil(key):
        r = cals.get(key)
        if not r or str(r.get("ok")) not in ("1", "True"):
            return None
        try:
            return float(r["own_ceiling_mops"])
        except (TypeError, ValueError):
            return None

    c_min, c_ctl = ceil(F_CEIL_MIN), ceil(F_CEIL_CTL)
    r_m = rate_ops_s / 1e6
    cert = {"f0_run": os.path.basename(os.path.normpath(f0_dir)),
            "c_min_mops": c_min, "c_ctl_mops": c_ctl,
            "R_ops_s": rate_ops_s, "R_mops": r_m, "role": role,
            "spec": "doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md 4.2"}
    if c_min is None or c_ctl is None:
        cert.update(ok=False, rule="both F0 ceilings must exist and hold "
                                   "still (IQR/median <= 0.05)")
    elif role == "A":
        cert.update(ok=bool(r_m <= ROLE_A_MAX * c_min),
                    rule="R_A <= 0.60 x c_min")
    else:
        cert.update(ok=bool(ROLE_B_MIN * c_min <= r_m <= ROLE_B_CTL * c_ctl),
                    rule="1.50 x c_min <= R_B <= 0.20 x c_ctl")
    return cert


def fixed_refusal(a):
    """--phase F's preconditions (spec 2026-09-11 section 4.2), as a message,
    or None when they hold. The three flags mean nothing outside F."""
    if a.phase != "F":
        if a.fixed_ops_s is not None or a.from_f0 or a.fixed_role:
            return ("--fixed-ops-s / --from-f0 / --fixed-role only mean "
                    "anything for --phase F")
        return None
    if a.fixed_ops_s is None or not a.fixed_ops_s > 0:
        return ("--phase F needs --fixed-ops-s, the absolute offered rate "
                "for the whole pool; it is never defaulted")
    if not a.from_f0:
        return ("--phase F needs --from-f0 <F0 run dir>: the rate is "
                "admitted against that run's same-boot ceilings")
    if a.fixed_role not in ("A", "B"):
        return ("--phase F needs --fixed-role A|B: A is the rate every rung "
                "delivers (the main figure), B the one that saturates past "
                "the knee")
    return None


def merge_manifest(run_dir, extra):
    """Add @extra to the run's manifest.json; keep the probe's own copy as
    raw/manifest.json.asrun."""
    path = os.path.join(run_dir, "manifest.json")
    if not os.path.isfile(path):
        return
    with open(path) as f:
        m = json.load(f)
    keep = os.path.join(run_dir, "raw", "manifest.json.asrun")
    if not os.path.exists(keep):
        os.makedirs(os.path.dirname(keep), exist_ok=True)
        with open(keep, "w") as f:
            json.dump(m, f, indent=2)
    m.update(extra)
    m["merged_by"] = "python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py"
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(m, f, indent=2)
    os.replace(tmp, path)


def lowrate_from(b_run):
    """Read selected_lowrate from a completed sweep-B run's reducer output.

    ds section 4.3: the value is chosen MECHANICALLY and its provenance travels
    with it. Returning it without the source string would let sweep A's
    manifest record a number nobody can trace back to the run that selected it.
    """
    path = os.path.join(b_run, "analysis", "lowrate_selection.json")
    if not os.path.isfile(path):
        raise SystemExit(
            f"REFUSED: {path} is missing. Run reduce.py on the sweep-B run "
            f"first; sweep A's rate may not be chosen by hand (ds 4.3).")
    with open(path) as f:
        sel = json.load(f)
    if not sel.get("selected_ops_s"):
        raise SystemExit(
            f"REFUSED: {path} has no selected rate: {sel.get('reason', '?')}. "
            f"ds 4.3 forbids renaming the lowest target `lowrate` -- refine "
            f"the B ladder downward and re-run B instead.")
    return float(sel["selected_ops_s"]), sel.get("source", os.path.basename(b_run))


def selftest():
    fails = 0

    def check(c, m):
        nonlocal fails
        if not c:
            fails += 1
            print(f"  FAIL {m}")

    # The tenant pattern must match TRUNCATED names and nothing else.
    for name in ("rsf_ws_bwlat_p", "dram_bwlat_prob", "re_rsf_probe", "bw_run"):
        check(RIG_BINS.match(name), f"{name} is recognised as a rig tenant")
    for name in ("rsf_ws_bwlat_probe", "bash", "python3", "claude", ""):
        check(not RIG_BINS.match(name), f"{name} is NOT matched")
    check(all(len(p) <= 15 for p in RIG_BINS.pattern
              .replace("^(", "").replace(")$", "").split("|")),
          "every alternative fits in comm's 15 bytes")

    # This experiment must never appear as its own tenant under a full name.
    check(RIG_BINS.match("rsf_ws_bwlat_p") is not None,
          "the probe's own truncated name is in the list, so two campaigns "
          "cannot overlap")

    check(set(PHASE_ARGS) == {"0", "B", "AC", "D", "BR", "F0", "F"},
          "seven phases (ds rev 2 adds D; the 2026-08-29 patch adds BR; "
          "the 2026-09-11 fixed-rate rerun adds F0 and F)")

    # ---- the 2026-09-11 fixed-rate rerun ----------------------------------
    f0 = PHASE_ARGS["F0"]
    check(f0[f0.index("--ac-modes") + 1] == "balanced_unpaced",
          "F0 measures the ceiling only")
    check(f0[f0.index("--ws-mb") + 1] == "32", "F0 is the 32 MB rung only")
    check(f0[f0.index("--paths") + 1] == "s0_hdm,s0_s0dram",
          "F0 measures c_min's and c_ctl's paths")
    check(F0_REPS == ["--reps", "5", "--dense-reps", "5"], "F0 is 5 reps")
    fa = PHASE_ARGS["F"]
    check(fa[fa.index("--ac-modes") + 1] == "fixed,balanced_unpaced",
          "F carries the balanced twin that decides `saturated`")
    check(fa[fa.index("--paths") + 1] == "s0_s0dram,s0_s1dram,s0_hdm,s1_hdm",
          "F sweeps all four paths")
    check("--fixed-ops-s" not in fa, "F's rate comes from the command line")
    for name, pa in (("F0", f0), ("F", fa)):
        check(pa[pa.index("--epoch-group") + 1] == "32" and
              pa[pa.index("--epoch-lead-max") + 1] == "1",
              f"{name} carries the frozen credit 32 / 1 (probe default 4 / 2)")
    apf = build_parser()
    for argv, why in (
            (["--phase", "F", "--from-f0", "x", "--fixed-role", "A"],
             "F without --fixed-ops-s is REFUSED"),
            (["--phase", "F", "--fixed-ops-s", "128e6", "--fixed-role", "A"],
             "F without --from-f0 is REFUSED"),
            (["--phase", "F", "--fixed-ops-s", "128e6", "--from-f0", "x"],
             "F without --fixed-role is REFUSED"),
            (["--phase", "AC", "--fixed-ops-s", "1e6"],
             "--fixed-ops-s outside F is REFUSED")):
        check(fixed_refusal(apf.parse_args(argv)) is not None, why)
    check(fixed_refusal(apf.parse_args(
        ["--phase", "F", "--fixed-ops-s", "128e6", "--from-f0", "x",
         "--fixed-role", "A"])) is None, "a complete --phase F passes")
    check(run_id("F", "read", "r128").startswith("sweepF_read_") and
          run_id("F0", "read", "c").startswith("sweepF0_read_"),
          "F / F0 run ids")
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        os.makedirs(os.path.join(td, "analysis"))
        hdr = ("path_id,ws_display_mb,n_admitted,own_ceiling_mops,q1,q3,iqr,"
               "iqr_over_median,ok,reason\n")
        with open(os.path.join(td, "analysis", "own_ceilings.csv"), "w") as f:
            f.write(hdr + "s0_hdm,32,5,250.0,249,251,2,0.008,1,\n"
                          "s0_s0dram,32,5,10000.0,9990,10010,20,0.002,1,\n")
        check(fixed_admission(td, 128e6, "A")["ok"], "R_A 128 <= 0.60 x 250")
        check(not fixed_admission(td, 160e6, "A")["ok"],
              "R_A 160 > 0.60 x 250 is refused")
        check(fixed_admission(td, 512e6, "B")["ok"],
              "R_B 512 inside [1.5 x 250, 0.2 x 10000]")
        check(not fixed_admission(td, 300e6, "B")["ok"],
              "R_B 300 < 1.50 x 250 is refused")
        with open(os.path.join(td, "analysis", "own_ceilings.csv"), "w") as f:
            f.write(hdr + "s0_hdm,32,5,250.0,200,300,100,0.4,0,unstable\n"
                          "s0_s0dram,32,5,10000.0,9990,10010,20,0.002,1,\n")
        check(not fixed_admission(td, 128e6, "A")["ok"],
              "an unstable c_min admits nothing")
    # BR sweeps the six queue rows against their OWN ceilings, so --paths must
    # not narrow them, and it must not carry a lowrate: it never selects one.
    check(PHASE_ARGS["BR"] == ["--mode", "br"],
          "BR sweeps its own six rows -- --paths must NOT narrow them")
    check("--lowrate-ops-s" not in PHASE_ARGS["BR"],
          "BR never carries a lowrate: B-common owns that selection")
    a_br = build_parser().parse_args(["--phase", "BR", "--op", "read"])
    check(not needs_from_b(a_br),
          "BR does not need --from-b -- it is not sweep A")
    check(run_id("BR", "read", "x").startswith("sweepBR_read_"),
          "BR run id")
    # Phase D must never be able to publish: it runs the free-running
    # diagnostic only, so no `balanced_unpaced` cell -- and therefore no
    # uniform_perf_admitted row -- can come out of it.
    check(PHASE_ARGS["D"][PHASE_ARGS["D"].index("--ac-modes") + 1] == "unpaced",
          "phase D runs the diagnostic mode ONLY")
    check(PHASE_ARGS["D"][PHASE_ARGS["D"].index("--paths") + 1] == "s0_hdm",
          "phase D is the treatment path only")
    check(PHASE_ARGS["0"][:2] == ["--mode", "pilot"], "phase 0 is the pilot")
    check("--paths" in PHASE_ARGS["0"] and
          PHASE_ARGS["0"][PHASE_ARGS["0"].index("--paths") + 1] == "s0_hdm",
          "phase 0 uses s0_hdm only (ds 4.1)")
    check(PHASE_ARGS["B"] == ["--mode", "queue"],
          "sweep B sweeps its own six rows -- --paths must NOT narrow them")
    check(PHASE_ARGS["AC"][PHASE_ARGS["AC"].index("--paths") + 1]
          == "s0_s0dram,s0_s1dram,s0_hdm,s1_hdm",
          "A+C sweeps all four paths on one figure")
    check(COMMON[COMMON.index("--reps") + 1] == "5", "ds 4.2/4.4: rep = 5")
    check(COMMON[COMMON.index("--dense-reps") + 1] == "7",
          "ds 4.4: 14-24 MB is rep = 7")
    check(COMMON[COMMON.index("--pattern") + 1] == "permute",
          "the formal pattern is permute; sequential is a post-hoc control "
          "only (ds 3.4)")

    rid = run_id("AC", "read", "x")
    check(rid.startswith("sweepAC_read_") and rid.endswith("_x"), f"run id {rid}")
    check(run_id("0", "write", "").startswith("phase0_write_"), "phase 0 run id")

    check(os.path.isdir(os.path.join(REPO, "src", "experiments",
                                     "rsf_ws_bwlat")),
          f"REPO resolves to the repo root, got {REPO}")
    check(os.path.isfile(os.path.join(REPO, "Makefile")), "REPO has the Makefile")

    # The AC phase must be unusable without a B run behind it.
    ap = build_parser()
    a = ap.parse_args(["--phase", "AC", "--op", "read"])
    check(a.from_b is None, "AC defaults to no --from-b ...")
    check(needs_from_b(a), "... and needs_from_b() then refuses it")
    a = ap.parse_args(["--phase", "B", "--op", "read"])
    check(not needs_from_b(a), "B does not need one")

    print("selftest: ok" if not fails else f"selftest: {fails} FAILURE(S)")
    return 1 if fails else 0


def needs_from_b(a):
    return a.phase == "AC" and not a.from_b


def build_parser():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--phase", choices=("0", "B", "AC", "D", "BR", "F0", "F"),
                    default="0")
    ap.add_argument("--fixed-ops-s", type=float, default=None,
                    help="--phase F only: the absolute offered rate for the "
                         "whole pool, ops/s (spec 2026-09-11 section 4.2)")
    ap.add_argument("--from-f0", default=None,
                    help="--phase F only: the reduced F0 run whose "
                         "own_ceilings.csv admits the rate")
    ap.add_argument("--fixed-role", choices=("A", "B"), default=None,
                    help="--phase F only: A = every rung delivers "
                         "(R <= 0.60 c_min), B = saturates past the knee "
                         "(1.50 c_min <= R <= 0.20 c_ctl)")
    ap.add_argument("--arm", default="",
                    help="phase D only: a name for this discriminator arm, "
                         "recorded in the run id and the label")
    ap.add_argument("--op", choices=("read", "write"), default="read")
    ap.add_argument("--from-b", default=None,
                    help="the completed sweep-B run directory that selected "
                         "this op's lowrate (required for --phase AC)")
    ap.add_argument("--label", default="")
    ap.add_argument("--clear-s", type=float, default=60.0,
                    help="seconds with no rig tenant before starting")
    ap.add_argument("--extra", nargs=argparse.REMAINDER, default=[],
                    help="everything after this is passed to the probe verbatim")
    ap.add_argument("--no-reduce", action="store_true")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the command and exit; touches nothing")
    ap.add_argument("--selftest", action="store_true")
    return ap


def main():
    a = build_parser().parse_args()
    if a.selftest:
        return selftest()

    if needs_from_b(a):
        print("REFUSED: --phase AC needs --from-b <sweep-B run dir>. Sweep A's "
              "rate is SELECTED from sweep B by the frozen rule in ds 4.3; "
              "picking it by hand is what that rule exists to forbid.",
              file=sys.stderr)
        return 1

    err = fixed_refusal(a)
    if err:
        print(f"REFUSED: {err}", file=sys.stderr)
        return 1

    if not os.path.exists(PROBE):
        print(f"REFUSED: {PROBE} is not built (make rsf_ws_bwlat_probe)",
              file=sys.stderr)
        return 1

    # An F run is named by its rate, e.g. `_r128`, unless a label is given.
    tag = a.arm or a.label or (f"r{a.fixed_ops_s / 1e6:g}"
                               if a.phase == "F" else "")
    rid = run_id(a.phase, a.op, tag)
    out = os.path.join(LOGDIR, rid)
    cmd = [PROBE] + COMMON + PHASE_ARGS[a.phase] + [
        "--op", a.op, "--out-dir", out,
        "--label", a.label or f"rsf_ws_bwlat phase {a.phase} {a.op}"
                              + (f" arm={a.arm}" if a.arm else ""),
    ]
    if a.phase == "D":
        # D_REPS comes AFTER COMMON so it wins the duplicate.
        cmd += D_REPS
    if a.phase == "F0":
        cmd += F0_REPS
    cert = None
    if a.phase == "F":
        cert = fixed_admission(a.from_f0, a.fixed_ops_s, a.fixed_role)
        print(f"[admission] role {a.fixed_role}: R = {cert['R_mops']:.6g} "
              f"Mops, c_min = {cert['c_min_mops']}, c_ctl = "
              f"{cert['c_ctl_mops']} ({cert['rule']}) -> "
              f"{'ok' if cert['ok'] else 'REFUSED'}")
        if not cert["ok"]:
            print("REFUSED: the fixed rate fails its admission rule (spec "
                  "2026-09-11 section 4.2). Pick a new --fixed-ops-s; this "
                  "script never lowers it.", file=sys.stderr)
            return 1
        cmd += ["--fixed-ops-s", repr(a.fixed_ops_s)]
    if a.phase == "AC":
        rate, src = lowrate_from(a.from_b)
        cmd += ["--lowrate-ops-s", repr(rate), "--lowrate-source", src]
        print(f"[lowrate] {rate:.6g} ops/s, selected by {src}")
    cmd += list(a.extra)

    if a.dry_run:
        print(" ".join(cmd))
        return 0

    if os.geteuid() != 0:
        print("REFUSED: needs root (hugepages, /proc/self/pagemap, mlock, "
              "/dev/cpu/*/msr). Re-run under sudo.", file=sys.stderr)
        return 1

    os.makedirs(LOGDIR, exist_ok=True)
    os.makedirs(os.path.dirname(RIGLOCK), exist_ok=True)

    lock = open(RIGLOCK, "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        print(f"[rig] another run holds {RIGLOCK} -- waiting")
        fcntl.flock(lock, fcntl.LOCK_EX)
    lock.write(f"{os.getpid()} rsf_ws_bwlat "
               f"{datetime.now(timezone.utc).isoformat()}\n")
    lock.flush()
    print(f"[rig] lock acquired (pid {os.getpid()})")
    wait_clear(a.clear_s)

    before = msr_1a4()
    print(f"[msr] 0x1a4 as-found: {before}")

    unc_before = uncore_limits()
    print(f"[uncore] as-found: " +
          ", ".join(f"{k}={v['min']}-{v['max']}" for k, v in unc_before.items()))

    print("[run] " + " ".join(cmd))
    t0 = time.time()

    # HOLD THE EXACT CHILD AND FORWARD SIGNALS TO IT. A `kill -INT` aimed at
    # this script -- or at a `sudo` wrapper -- does NOT reach the probe: sudo
    # does not forward, and the operator should not have to guess which of the
    # three processes to signal. The probe unwinds on SIGINT (closing the PMON
    # shutter, restoring the uncore pin through its own handle) and exits 130.
    proc = subprocess.Popen(cmd)

    def forward(signum, _frame):
        print(f"\n[run] got signal {signum}, forwarding to probe pid "
              f"{proc.pid} -- it will wind down and DISCARD the running cell",
              file=sys.stderr)
        try:
            proc.send_signal(signum)
        except ProcessLookupError:
            pass

    prev = {s_: signal.signal(s_, forward)
            for s_ in (signal.SIGINT, signal.SIGTERM)}
    try:
        rc = proc.wait()
    finally:
        for s_, h in prev.items():
            signal.signal(s_, h)
    print(f"[run] exit {rc} after {time.time() - t0:.1f}s")
    if rc == 130:
        print("[run] the probe was INTERRUPTED: the matrix is incomplete and "
              "this directory must not be promoted or resumed.", file=sys.stderr)

    # Spec 2026-09-11 section 7.2: `phase` and the admission certificate
    # belong in the manifest, which the probe writes only at exit -- so they
    # are merged in here, before the reducer (which reads `phase`) runs.
    if a.phase in ("F0", "F"):
        extra = {"phase": a.phase}
        if cert:
            extra.update(fixed_admission=cert, fixed_role=a.fixed_role,
                         from_f0=os.path.abspath(a.from_f0))
        merge_manifest(out, extra)

    if uncore_restore(unc_before):
        print("[uncore] restored by the runner -- the probe did not put it "
              "back, which is a defect worth chasing", file=sys.stderr)
    else:
        print("[uncore] verified back at its as-found limits")

    after = msr_1a4()
    if after != before:
        print(f"WARNING: MSR 0x1a4 is {after}, was {before}. A leaked 0x2f is "
              f"invisible and self-perpetuating -- restore it by hand: "
              f"wrmsr -a 0x1a4 {before[0] if before else '0x20'}",
              file=sys.stderr)
    else:
        print(f"[msr] 0x1a4 restored: {after}")

    # HAND THE RUN BACK FIRST, THEN REDUCE AS THE INVOKING USER.
    #
    # The order matters and it used to be the other way round. matplotlib is
    # installed in the user's `--user` site-packages (doc/testing.md), so a
    # reduce running as root cannot import it: on 2026-08-30 a 4.4 h campaign
    # reduced its CSVs correctly and then printed
    # `relative figure SKIPPED: No module named 'matplotlib'`, leaving the run
    # with no figure until it was redrawn by hand. Chowning first also means
    # `analysis/` is owned by the user rather than by root.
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

    # ONLY A COMPLETE PHASE IS REDUCED. Reducing an interrupted or failed run
    # produces an `analysis/` that looks like a campaign's -- including a
    # `lowrate_selection.json` that a later `--phase AC` would happily consume.
    if rc != 0:
        print(f"[reduce] SKIPPED: probe exited {rc}. An incomplete phase is "
              f"not reduced, so nothing downstream can mistake it for a "
              f"campaign.", file=sys.stderr)
    elif not a.no_reduce and os.path.isdir(out):
        red = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           "reduce.py")
        cmd_red = [sys.executable, red, "--run", out]
        user = os.environ.get("SUDO_USER")
        if user and os.geteuid() == 0:
            cmd_red = ["sudo", "-u", user, "-H"] + cmd_red
        subprocess.run(cmd_red, check=False)

    print(f"[run] artifacts in {out}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
