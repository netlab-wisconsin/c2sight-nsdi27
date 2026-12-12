#!/usr/bin/env python3
"""check_c2c.py — the validity gates for a run_path1_c2c.py campaign.

Run this BEFORE the extractor.  Every gate here answers one question of the
form "is this cell measuring the corner its name claims", and a cell that fails
is not a bad number, it is a number about something else.

    source          did the data come from another CORE, or from the LLC / from
                    DRAM?  Two independent witnesses, and they must agree.
    discrimination  does the negative control (same instrument, source =
                    memory) actually read differently ON THE WITNESSES?  A
                    witness that says "from a core" for both is not a witness.

                    NOT on the rate.  An earlier version of this file required
                    the cold twin to be materially SLOWER, which quietly
                    assumes "cache beats memory".  The first live pass falsified
                    that: reading a line out of a REMOTE socket's L2 measured
                    80.2 GiB/s against 87.2 for the same line out of remote
                    DRAM.  That is the result, not a broken control -- the
                    witnesses separated the two sources perfectly (cas_rd/op
                    0.028 vs 1.013, fwd_share 0.999 vs 0.000).  So the rate
                    ratio is REPORTED and never gated.
    pass length     one pass has two barrier releases and the slowest worker's
                    tail inside the timed span by construction.  A pass short
                    enough for that to matter reads LOW.  `skew` measures it
                    directly, so it is the gate; `pass_us` rides along.
    repeatability   3 passes of the same cell.  A spread beyond 1.25x is a
                    downclock, not a measurement.
    device rung     achieved / offered-load cap.  >= 0.95 means the point is
                    sitting on the ISSUE ENGINE, i.e. a lower bound on the
                    path, not the path's ceiling.
    holder intact   one write-back per line at the memory controller means the
                    measured pass is destroying the copy it reads.
    hygiene         the conductor landed where it was told; the prefetchers
                    were in the state the batch claims.

WHY THE SOURCE GATE READS A SHARE AND NOT A PER-OP FIGURE.  The read kernel
issues two 32 B AVX2 loads per 64 B line.  The first misses and is classified;
the second hits L1 and is not.  So a per-LINE event divided by lines has a
ceiling well under 1.0 -- measured ~0.81 on a corner whose forwards are ~100 %.
The honest denominator is the loads that WERE classified:

    fwd_share = fwd / (fwd + no_fwd + none + l3_miss)

which read 0.996 on the first live IntraC cell.  Reading fwd/op against a 0.9
threshold would have failed a cell that is 99.6 % forwards.

Usage:  python3 .../check_c2c.py log/path1_bw_lat/c2c_<ts> [--verbose]
Exit code: 0 if BAD == 0.
"""

import argparse
import csv
import glob
import json
import os
import sys

# --- thresholds ------------------------------------------------------------
FWD_SHARE_MIN = 0.90      # of classified loads, how many came from a core
CAS_HOT_MAX = 0.10        # a hot cell must not be reaching DRAM
CAS_COLD_MIN = 0.90       # ... and its cold twin must be reaching it
COLD_FWD_SHARE_MAX = 0.10 # a cold control must show ~no forwards
SKEW_MIN = 0.80           # below this the thread count, not the memory path,
                          # is pacing the cell
PASS_US_MIN = 50.0        # advisory: reported, not fatal, when skew is fine
REP_SPREAD_MAX = 1.25
ACH_CAP_BOUND = 0.95
CAS_WR_WB_MAX = 0.20      # ~1.0 would be one write-back per line
MEM_TERM_MAX = 0.05       # the per-core witness's own "this load reached
                          # memory / the L3" term, per op
DEV_COLD_CAS_RATIO_MAX = 0.90   # a device hot cell whose CAS/op is this close
                                # to its cold twin's is not distinguishable
                                # from reading memory


def parse_notes(s):
    out = {}
    for part in (s or "").split(";"):
        if "=" in part:
            k, v = part.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def fnum(d, k, default=None):
    try:
        return float(d[k])
    except (KeyError, ValueError, TypeError):
        return default


def load_rows(run_dir):
    rows = []
    for path in sorted(glob.glob(os.path.join(run_dir, "*", "p*", "bw.csv"))):
        rel = os.path.relpath(path, run_dir).split(os.sep)
        batch, pas = rel[0], rel[1]
        with open(path, newline="") as f:
            for r in csv.DictReader(f):
                r["_batch"] = batch
                r["_pass"] = pas
                r["_notes"] = parse_notes(r.get("notes", ""))
                rows.append(r)
    return rows


def gib_s(row):
    return fnum(row, "equiv_gibs", 0.0)


def check(run_dir, verbose=False):
    rows = load_rows(run_dir)
    if not rows:
        print("no rows under %s" % run_dir)
        return 1

    bad, warn = [], []

    def fail(case, why):
        bad.append("%-34s %s" % (case, why))

    def note(case, why):
        warn.append("%-34s %s" % (case, why))

    # --- per-cell gates ----------------------------------------------------
    by_case = {}
    for r in rows:
        case = r.get("case", "?")
        n = r["_notes"]
        by_case.setdefault((r["_batch"], case), []).append(r)

        is_cold = case.endswith(".cold") or r["_batch"].endswith("_cold")
        is_dev = "actor=device" in (r.get("notes") or "") or ".r" in case.rsplit(".", 1)[-1][:1]
        is_dev = (n.get("ntasks") is not None and "threads" not in n)

        # hygiene: the conductor went where it was told
        want = n.get("cond_cpu_want")
        got = n.get("cond_cpu")
        if want and got and want != "0" and want != got:
            fail(case, "conductor landed on cpu %s, not the requested %s" % (got, want))

        # source, witness 1: the memory controller.
        #
        # ON A HOT CELL THIS IS ADVISORY, NOT A GATE, whenever the per-core
        # witness ran -- because the iMC cannot tell "the load came from DRAM"
        # apart from "the home speculatively read DRAM while a cache forwarded
        # the line".  Measured on InterC, 2026-08-20: rem_dram/op stays at
        # 0.000-0.001 at EVERY thread count, i.e. no load was ever served by
        # memory, while imc_cas_rd/op falls 0.950 -> 0.031 as the thread count
        # goes 1 -> 16.  Those DRAM reads are speculation that the forward
        # beat, and the speculation is throttled as the load rises.  Gating on
        # it would have thrown away the 1, 2 and 4-thread points of a curve
        # whose own per-core counters say every single load was a remote HitM.
        #
        # It stays a HARD gate on a cold control (the control's whole job is to
        # reach memory) and on a cell with no per-core witness, e.g. a device
        # cell, where it is the only witness there is.
        has_core_witness = n.get("core_set") in ("xsnp", "remote")
        cas = fnum(n, "imc_cas_rd_per_op")
        if cas is None:
            note(case, "no imc_cas_rd_per_op -- the DRAM witness is missing")
        elif is_cold and cas < CAS_COLD_MIN:
            fail(case, "cold control reads cas_rd/op=%.4f < %.2f: it is NOT "
                       "coming from memory, so it discriminates nothing"
                       % (cas, CAS_COLD_MIN))
        elif not is_cold and cas > CAS_HOT_MAX:
            if has_core_witness:
                note(case, "imc_cas_rd/op=%.4f on a hot cell -- read it as the "
                           "home's SPECULATIVE memory read, not as the source; "
                           "the per-core witness below is what decides" % cas)
            else:
                # A DEVICE cell.  There is no per-core witness for a device
                # requester -- the core counters are per-cpu and the device is
                # not a cpu -- and the CHA groups that could answer are refused
                # under --repeat-with-setup, so the iMC is all there is.  But
                # the same speculation applies: the home reads memory in
                # parallel with the snoop for a device request too.  So the
                # test is against this cell's OWN cold twin at the SAME rung,
                # which is the pure-DRAM number for that offered load.
                # Indistinguishable from it -> the row cannot claim a cache
                # hit.  Materially below it -> a mixture the iMC alone cannot
                # resolve, recorded as a blind spot rather than a verdict.
                r["_dev_cas"] = cas

        # source, witness 2: the per-core data-source counters
        if n.get("core_set") in ("xsnp", "remote"):
            if n["core_set"] == "xsnp":
                fwd = fnum(n, "xsnp_fwd", 0.0)
                oth = (fnum(n, "xsnp_no_fwd", 0.0) + fnum(n, "xsnp_none", 0.0)
                       + fnum(n, "l3_miss", 0.0))
            else:
                fwd = fnum(n, "rem_hitm", 0.0) + fnum(n, "rem_fwd", 0.0)
                # l3_miss counts every one of these loads, so the identified
                # total is l3_miss itself; rem_dram is the part that reached
                # memory.  Use the miss count when it is the larger, so a
                # forward-poor cell cannot hide behind a small denominator.
                oth = max(fnum(n, "rem_dram", 0.0),
                          fnum(n, "l3_miss", 0.0) - fwd)
            tot = fwd + oth
            share = (fwd / tot) if tot > 0 else 0.0
            r["_fwd_share"] = share
            if is_cold:
                if share > 0.5:
                    fail(case, "cold control still shows %.3f of classified "
                               "loads coming from a core" % share)
            elif tot <= 0:
                fail(case, "no classified loads at all -- the witness did not run")
            elif share < FWD_SHARE_MIN:
                fail(case, "fwd_share=%.3f < %.2f (fwd=%.0f other=%.0f): the "
                           "data did not come from another core"
                     % (share, FWD_SHARE_MIN, fwd, oth))
            # The DIRECT memory term of the same retirement-based witness.
            # fwd_share is a ratio and can look healthy while a real memory
            # component hides in a large denominator, so the term that says
            # "this load reached memory" is gated on its own, per op.
            ops_here = fnum(r, "completed_ops", 0.0)
            if not is_cold and ops_here > 0:
                direct = (fnum(n, "rem_dram", 0.0) if n["core_set"] == "remote"
                          else fnum(n, "xsnp_none", 0.0)) / ops_here
                lab = ("rem_dram" if n["core_set"] == "remote" else "xsnp_none")
                r["_direct_mem"] = direct
                if direct > MEM_TERM_MAX:
                    fail(case, "%s/op=%.4f > %.3f: %s of the loads were served "
                               "by %s, not by another core"
                         % (lab, direct, MEM_TERM_MAX, "%.1f%%" % (direct * 100),
                            "memory" if n["core_set"] == "remote" else "the L3"))

        # pass length / lockstep skew
        skew = fnum(n, "skew", fnum(n, "cold_skew"))
        pus = fnum(n, "pass_us", fnum(n, "cold_pass_us"))
        if skew is not None and skew < SKEW_MIN:
            fail(case, "skew=%.3f < %.2f: the workers idled on the barrier, so "
                       "the thread count and not the memory path set this rate"
                 % (skew, SKEW_MIN))
        elif pus is not None and pus < PASS_US_MIN:
            note(case, "pass is %.1f us (< %.0f) but skew=%.3f is healthy: "
                       "treat the rate as a lower bound"
                 % (pus, PASS_US_MIN, skew if skew is not None else -1))

        # the holder must survive the pass that reads it
        wb = fnum(n, "imc_cas_wr", None)
        ops = fnum(r, "completed_ops", 0.0)
        if wb is not None and ops > 0:
            wb_per_op = wb / ops
            r["_wb_per_op"] = wb_per_op
            if not is_cold and wb_per_op > CAS_WR_WB_MAX:
                # NOT a validity problem by itself.  A cross-socket forward
                # writes the dirty line back to its home as part of serving
                # it -- measured 1.0008 write-CAS per op on InterC against
                # 0.0055 on IntraC, with fwd_share 0.999 on both, so every op
                # still got its forward.  Report it as the mechanism it is;
                # the source gates above are what decide admissibility.
                note(case, "imc_cas_wr/op=%.3f: this path writes the line back "
                           "to its home as part of forwarding it" % wb_per_op)

        # device: is this point on the issue engine or on the path?
        cap = fnum(n, "rate_cap_mops")
        ach = fnum(r, "complete_mops")
        if cap and ach:
            r["_ach_cap"] = ach / cap
        _ = is_dev

    # --- device hot vs its own cold twin, rung by rung --------------------
    cold_cas = {}
    for r in rows:
        if not r["_batch"].endswith("_cold"):
            continue
        c = fnum(r["_notes"], "imc_cas_rd_per_op")
        if c is not None:
            cold_cas.setdefault(r.get("case", "").replace("_cold.", "."),
                                []).append(c)
    for r in rows:
        if "_dev_cas" not in r:
            continue
        if r["_batch"] != "dev":
            # dev_shared / dev_llc are PROBES, not figure data: they exist to
            # compare two hints on one placement and have no cold twin by
            # design.  Their source question is answered in the log, not here.
            continue
        case = r.get("case", "?")
        twin = cold_cas.get(case.replace(".dev.", ".dev_cold.")) \
            or cold_cas.get(case)
        if not twin:
            fail(case, "imc_cas_rd/op=%.4f and no cold twin to compare it "
                       "with: the source is undetermined" % r["_dev_cas"])
            continue
        cm = sorted(twin)[len(twin) // 2]
        ratio = r["_dev_cas"] / cm if cm > 0 else 1.0
        if ratio >= DEV_COLD_CAS_RATIO_MAX:
            fail(case, "imc_cas_rd/op=%.4f is %.2fx its cold twin's %.4f: "
                       "indistinguishable from reading DRAM, so this rung "
                       "cannot be claimed as a cache hit"
                 % (r["_dev_cas"], ratio, cm))
        else:
            note(case, "BLIND SPOT: imc_cas_rd/op=%.4f, %.2fx its cold twin's "
                       "%.4f.  Below memory, but a device requester has no "
                       "per-core witness, so the split between the home's "
                       "speculative read and real memory service is not "
                       "resolvable here" % (r["_dev_cas"], ratio, cm))

    # --- across passes: repeatability -------------------------------------
    agg = {}
    for (batch, case), rs in by_case.items():
        vals = [gib_s(r) for r in rs if gib_s(r) > 0]
        if len(vals) >= 2:
            lo, hi = min(vals), max(vals)
            if lo > 0 and hi / lo > REP_SPREAD_MAX:
                fail(case, "3-pass spread %.2fx > %.2fx (%.1f..%.1f GiB/s): "
                           "a downclock, not a measurement"
                     % (hi / lo, REP_SPREAD_MAX, lo, hi))
        agg[(batch, case)] = vals

    # --- hot vs cold: does the control actually discriminate? -------------
    # On the WITNESSES.  The rate ratio is printed beside it because it is a
    # result in its own right -- and on the cross-socket path it comes out
    # ABOVE 1.0, which is the whole reason this is not a gate.
    for (batch, case), rs in by_case.items():
        if not case.endswith(".cold"):
            continue
        hot_case = case[: -len(".cold")]
        hot_rows = by_case.get((batch, hot_case))
        if not hot_rows:
            continue
        hw = [(fnum(r["_notes"], "imc_cas_rd_per_op", -1.0),
               r.get("_fwd_share", -1.0)) for r in hot_rows]
        cw = [(fnum(r["_notes"], "imc_cas_rd_per_op", -1.0),
               r.get("_fwd_share", -1.0)) for r in rs]
        sep = (max(c for c, _ in hw) <= CAS_HOT_MAX
               and min(c for c, _ in cw) >= CAS_COLD_MIN
               and min(f for _, f in hw) >= FWD_SHARE_MIN
               and max(f for _, f in cw) <= COLD_FWD_SHARE_MAX)
        if not sep:
            fail(case, "hot and cold are NOT separated by the witnesses: "
                       "hot cas/op<=%.3f fwd>=%.3f, cold cas/op>=%.3f fwd<=%.3f"
                 % (max(c for c, _ in hw), min(f for _, f in hw),
                    min(c for c, _ in cw), max(f for _, f in cw)))
        hot_g, cold_g = agg.get((batch, hot_case)), agg.get((batch, case))
        if hot_g and cold_g:
            hm = sorted(hot_g)[len(hot_g) // 2]
            cm = sorted(cold_g)[len(cold_g) // 2]
            if hm > 0:
                note(case, "RESULT (not a gate): cold %.1f GiB/s vs hot %.1f "
                           "= %.2fx%s"
                     % (cm, hm, cm / hm,
                        "  <- MEMORY BEATS THE CACHE ON THIS PATH"
                        if cm > hm else ""))

    # --- report ------------------------------------------------------------
    print("=== %s ===" % run_dir)
    print("  rows: %d in %d cells" % (len(rows), len(by_case)))
    if verbose:
        hdr = ("%-34s %-4s %9s %8s %7s %8s %8s"
               % ("case", "pass", "GiB/s", "cas_rd", "skew", "fwd_shr", "ach/cap"))
        print("  " + hdr)
        for r in sorted(rows, key=lambda x: (x["_batch"], x.get("case", ""),
                                             x["_pass"])):
            n = r["_notes"]
            print("  %-34s %-4s %9.2f %8s %7s %8s %8s"
                  % (r.get("case", "?"), r["_pass"], gib_s(r),
                     n.get("imc_cas_rd_per_op", "-"),
                     n.get("skew", n.get("cold_skew", "-")),
                     ("%.3f" % r["_fwd_share"]) if "_fwd_share" in r else "-",
                     ("%.3f" % r["_ach_cap"]) if "_ach_cap" in r else "-"))

    for w in warn:
        print("  WARN %s" % w)
    for b in bad:
        print("  BAD  %s" % b)
    print("  BAD: %d   WARN: %d" % (len(bad), len(warn)))

    man = os.path.join(run_dir, "manifest.json")
    if os.path.exists(man):
        with open(man) as f:
            m = json.load(f)
        print("  msr_1a4_before_run : %s" % m.get("msr_1a4_before_run"))
        print("  restore mismatch   : %s" % (m.get("msr_1a4_restore_mismatch") or "none"))
        fails = [c for c in m.get("cells", []) if c.get("rc", 0) != 0]
        if fails:
            print("  cells with rc != 0 : %d" % len(fails))
            for c in fails[:8]:
                print("    %s rc=%s%s" % (c["case"], c["rc"],
                                          " TIMEOUT" if c.get("timed_out") else ""))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    ap.add_argument("--verbose", "-v", action="store_true")
    a = ap.parse_args()
    return check(a.run_dir, a.verbose)


if __name__ == "__main__":
    sys.exit(main())
