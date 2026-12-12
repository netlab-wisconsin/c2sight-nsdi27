#!/usr/bin/env python3
"""
check_levels_xcore — the gate and the hypothesis tests for a levels_xcore batch.

Run it the moment run_path1_levels.sh finishes, BEFORE extracting anything.
It answers two different questions and prints them separately:

  PART 1, the gate.  Is every cell usable?  A cell fails if any repetition is
  invalid, if the interferer did not deliver the rate its label claims, or if
  the three repetitions disagree by more than REP_SPREAD_MAX (the signature of
  a downclocked victim core -- see extract_path1.py, which refuses such a run
  anyway).  `BAD: 0` is the pass condition; anything else names the cell to
  delete and re-run (the runner skips cells that already have a result.csv).

  PART 2, the three hypotheses the v2 construction was built to test
  (doc/specs/done/2026-08-20-path1-ldir-xcore-interferer-plan.zh.md, D2/D3/D5):

    D5  Inter-C == Intra-C under a cross-core writer.  If the LDir resolves
        the transfer inside the socket, the home's distance cannot matter and
        the two panels must agree.  A gap says S1 only holds S and the upgrade
        crosses UPI -- which would be a finding, not bad data.
    D2  `none` (the pool PARKED) == `unrel_rd` at the private levels.  Both
        run eight threads on the same cores at the same clock point; the only
        difference is whether they touch memory.  A gap means unrelated
        traffic has a real structural cost of its own.
    D3  p50 ~ mean at L1 under a cross-core writer.  The interferer is
        wave-paced, and at a coarse chunk its bursts make every victim sample
        either all-fast or all-slow, so p50 reads the unloaded value while the
        mean carries the conflict.  A large gap means the chunk is still too
        coarse for this rung and the figure's statistic cannot see the effect.

Usage:  python3 python/experiments/path1_bw_lat/check_levels_xcore.py [run_dir]
"""
import csv
import glob
import os
import statistics as st
import sys

REP_SPREAD_MAX = 1.25          # same threshold extract_path1.py freezes on
INTERF_BAND = (1.9, 2.1)
WANT_CHUNK = 16
LEVELS = ["L1", "L2", "LLC"]
CONDS = ["none", "unrel_rd", "ring_rd", "unrel_wr", "ring_wr"]


# The columns every check below dereferences. A cell that is still being
# written has a torn last row, and a torn row read as a real one crashes the
# gate mid-batch -- so incomplete rows are dropped here, once, rather than
# guarded at twenty use sites.
NEED = ("target_bw_gib_s", "lat_p50_ns", "lat_mean_ns", "valid",
        "interf_target_gib_s", "interf_achieved_gib_s")


def load(run, name):
    p = os.path.join(run, name, "result.csv")
    if not os.path.exists(p):
        return None
    out = []
    for r in csv.DictReader(open(p)):
        if all(r.get(k) not in (None, "") for k in NEED):
            out.append(r)
    return out or None


def p50_by_target(rows):
    """target -> median p50 over the repetitions."""
    d = {}
    for r in rows:
        if r.get("valid") == "1":
            d.setdefault(r["target_bw_gib_s"], []).append(float(r["lat_p50_ns"]))
    return {k: st.median(v) for k, v in d.items() if v}


def rep_spread(rows):
    per = {}
    for r in rows:
        if r.get("valid") == "1":
            per.setdefault(r.get("rep", "1"), []).append(float(r["lat_p50_ns"]))
    meds = [st.median(v) for v in per.values() if v]
    if len(meds) < 2 or min(meds) <= 0:
        return 1.0
    return max(meds) / min(meds)


def chunk_of(run, name):
    import json
    p = os.path.join(run, name, "manifest.json")
    try:
        return json.load(open(p)).get("interf_chunk_lines", 256)
    except (OSError, ValueError):
        return None


def main():
    run = sys.argv[1] if len(sys.argv) > 1 else sorted(
        glob.glob("log/path1_bw_lat/levels_xcore_*"))[-1]
    print("run: %s\n" % run)

    # ---- PART 1: the gate ------------------------------------------------
    print("=== PART 1: the gate ===")
    print("%-28s %6s %7s %7s %6s  %s"
          % ("cell", "p50@0", "p50@150", "ach", "spread", "flags"))
    bad = 0
    cells = {}
    for name in sorted(os.path.basename(os.path.dirname(p))
                       for p in glob.glob(run + "/*/result.csv")):
        rows = load(run, name)
        cells[name] = rows
        if not rows:
            print("%-28s  (no complete rows yet -- still running?)" % name)
            bad += 1
            continue
        inval = sum(1 for r in rows if r.get("valid") != "1")
        tgt = float(rows[0]["interf_target_gib_s"])
        ach = [float(r["interf_achieved_gib_s"]) for r in rows
               if r["target_bw_gib_s"] != "0.000"]
        sp = rep_spread(rows)
        p50 = p50_by_target(rows)
        ck = chunk_of(run, name)
        flags = []
        if inval:
            flags.append("INVALID=%d" % inval)
        if tgt > 0 and (min(ach) < INTERF_BAND[0] or max(ach) > INTERF_BAND[1]):
            flags.append("ACH=%.2f-%.2f" % (min(ach), max(ach)))
        if tgt == 0 and max(ach) > 0.01:
            flags.append("PARKED-POOL-MOVED=%.3f" % max(ach))
        if sp > REP_SPREAD_MAX:
            flags.append("SPREAD=%.2f" % sp)
        if ck != WANT_CHUNK:
            flags.append("CHUNK=%s" % ck)
        if flags:
            bad += 1
        print("%-28s %6.1f %7.1f %7.4f %6.3f  %s"
              % (name, p50.get("0.000", -1), p50.get("150.000", -1),
                 st.median(ach) if ach else 0.0, sp, " ".join(flags)))
    print("\nBAD: %d\n" % bad)

    # ---- PART 2: the three hypotheses ------------------------------------
    def get(panel, level, cond, tgt):
        rows = cells.get("%s_%s_%s" % (panel, level, cond))
        if not rows:
            return None
        return p50_by_target(rows).get(tgt)

    print("=== PART 2: the hypotheses ===")
    print("\nD5  Inter-C == Intra-C under a cross-core writer (limit 2.0 ns)")
    print("%-6s %8s %10s %10s %8s  %s"
          % ("level", "load", "intraC", "interC", "diff", "verdict"))
    for lv in LEVELS:
        for tgt, lab in (("0.000", "0"), ("150.000", "150")):
            a = get("intraC", lv, "ring_wr", tgt)
            b = get("interC", lv, "ring_wr", tgt)
            if a is None or b is None:
                continue
            d = b - a
            print("%-6s %8s %10.1f %10.1f %+8.1f  %s"
                  % (lv, lab, a, b, d, "ok" if abs(d) <= 2.0 else "D5 BROKEN"))

    print("\nD2  parked `none` == `unrel_rd` at the private levels (limit 0.2 ns)")
    print("%-6s %-7s %8s %10s %10s %8s  %s"
          % ("level", "panel", "load", "none", "unrel_rd", "diff", "verdict"))
    for lv in LEVELS:
        for panel in ("intraC", "interC"):
            for tgt, lab in (("0.000", "0"), ("150.000", "150")):
                a = get(panel, lv, "none", tgt)
                b = get(panel, lv, "unrel_rd", tgt)
                if a is None or b is None:
                    continue
                d = b - a
                lim = 0.2 if lv != "LLC" else 2.0
                print("%-6s %-7s %8s %10.1f %10.1f %+8.1f  %s"
                      % (lv, panel, lab, a, b, d,
                         "ok" if abs(d) <= lim else "unrel has a cost of its own"))

    print("\nD3  p50 ~ mean under a cross-core writer (limit 30 %)")
    print("%-6s %-7s %8s %8s %8s %8s  %s"
          % ("level", "panel", "load", "p50", "mean", "gap%", "verdict"))
    for lv in LEVELS:
        for panel in ("intraC", "interC"):
            rows = cells.get("%s_%s_ring_wr" % (panel, lv))
            if not rows:
                continue
            for tgt, lab in (("0.000", "0"), ("150.000", "150")):
                p = [float(r["lat_p50_ns"]) for r in rows
                     if r["target_bw_gib_s"] == tgt and r.get("valid") == "1"]
                m = [float(r["lat_mean_ns"]) for r in rows
                     if r["target_bw_gib_s"] == tgt and r.get("valid") == "1"]
                if not p or not m:
                    continue
                pv, mv = st.median(p), st.median(m)
                gap = 100.0 * (mv - pv) / pv if pv else 0.0
                print("%-6s %-7s %8s %8.1f %8.1f %+7.1f%%  %s"
                      % (lv, panel, lab, pv, mv, gap,
                         "ok" if abs(gap) <= 30 else "chunk still too coarse"))

    # ---- the results table log.md 9.1 quotes ------------------------------
    print("\n=== the p50 table (0 -> 150 GiB/s), for log.md 9.1 ===")
    for panel in ("intraC", "interC"):
        print("\n%s" % panel)
        print("| level | No interf. | Unrelated | CC read | CC write |")
        print("|---|---:|---:|---:|---:|")
        for lv in LEVELS:
            cs = []
            for c in ("none", "unrel_rd", "ring_rd", "ring_wr"):
                a = get(panel, lv, c, "0.000")
                b = get(panel, lv, c, "150.000")
                cs.append("%.1f -> %.1f" % (a, b) if a is not None
                          and b is not None else "--")
            print("| %s | %s |" % (lv, " | ".join(cs)))

    # ---- PART 3: did every cell keep its samples? -------------------------
    # New since 2026-08-20. Both sinks REFUSE to arm when the filesystem is
    # nearly full and say so in the manifest, and a byte cap that truncates
    # counts what it dropped -- so "the run has a raw_datadir" is not the same
    # as "the run kept its distributions", and only the manifest can tell them
    # apart. Root on this box has sat at 99-100 % all week, which is exactly
    # when this check earns its place.
    print("\n=== PART 3: samples kept ===")
    sys.path.insert(0, "python")
    try:
        from lib.run_samples import Run
    except ImportError:
        print("  python/lib/run_samples.py not importable -- skipped")
        return 0
    want_vecs = None
    short = 0
    for name in sorted(cells):
        try:
            r = Run(os.path.join(run, name))
            cap, raw, dropped = r.kept_samples()
            nv, nh = len(r.index()), len(r.hists())
        except (OSError, ValueError, KeyError) as e:
            print("%-28s  UNREADABLE: %s" % (name, e))
            short += 1
            continue
        if want_vecs is None:
            want_vecs = nv          # the first cell sets the campaign's shape
        flags = []
        if raw != "on":
            flags.append("RAW=%s" % raw)
        if any(dropped):
            flags.append("DROPPED=%s" % (dropped,))
        if nv != want_vecs:
            flags.append("VECS=%d want %d" % (nv, want_vecs))
        if nh < 2 * nv:
            flags.append("HISTS=%d" % nh)
        if flags:
            short += 1
        print("%-28s vec %3d  hist %3d  cap=%-22s %s"
              % (name, nv, nh, cap, " ".join(flags)))
    print("\nSAMPLE-SHORT CELLS: %d" % short)

    # ---- PART 3b: does each vector actually belong to the row it joins to? -
    # A mis-joined vector is invisible: it produces a plausible I-bar on the
    # wrong point. The join is reconstructed from the sweep order (see
    # Run.hbl_cells), and that order alternates direction per repetition, so
    # the failure mode is an off-by-one-rung pairing that looks fine.
    #
    # THE BOUND IS DERIVED FROM THE PRINT FORMAT, NOT FROM THE OBSERVED WORST
    # CASE. result.csv writes lat_p50_ns with "%.1f", so a CORRECT join can
    # still differ by up to half of 0.1 -- and picking the tolerance from the
    # observed maximum is exactly how a real off-by-one survives, because a
    # real off-by-one also produces "the biggest number I saw". Credit to the
    # path2 session, which hit this as a false failure at exactly 0.0500 ns.
    #
    # The other half is reproducing the probe's arithmetic rather than an
    # equivalent one: host_tsc_to_ns() returns uint64_t, so the tick median is
    # truncated to whole NANOSECONDS before the division by hops. Skipping
    # that adds up to 1/512 ns and pushes correct joins over the bound --
    # which is how a bound gets loosened until it stops catching anything.
    # Run.hbl_p50_as_printed() does it the probe's way.
    P50_PRINT_HALF_ULP_NS = 0.05
    print("\n=== PART 3b: join check (bound %.3f ns = half of the CSV's "
          "%%.1f) ===" % P50_PRINT_HALF_ULP_NS)
    joined = mismatched = 0
    worst, worst_where = 0.0, ""
    for name in sorted(cells):
        try:
            r = Run(os.path.join(run, name))
            _ = r.manifest["tsc_per_ns"], r.manifest["victim_hops"]
        except (OSError, ValueError, KeyError):
            continue
        for row in cells[name]:
            if row.get("valid") != "1":
                continue
            try:
                v = r.hbl_pass(row["rep"], row["target_bw_gib_s"])
            except KeyError:
                mismatched += 1
                print("  %s rep%s target %s: NO VECTOR"
                      % (name, row["rep"], row["target_bw_gib_s"]))
                continue
            got = r.hbl_p50_as_printed(v)
            d = abs(got - float(row["lat_p50_ns"]))
            joined += 1
            if d > worst:
                worst, worst_where = d, "%s rep%s t%s" % (
                    name, row["rep"], row["target_bw_gib_s"])
            if d > P50_PRINT_HALF_ULP_NS + 1e-9:
                mismatched += 1
                print("  %s rep%s target %s: p50 %.4f vs CSV %s  (%.4f ns)"
                      % (name, row["rep"], row["target_bw_gib_s"], got,
                         row["lat_p50_ns"], d))
    print("joined %d, mismatched %d, worst %.4f ns (%s)"
          % (joined, mismatched, worst, worst_where))
    if mismatched:
        print("\nJOIN CHECK FAILED -- the vectors do not belong to the rows "
              "they pair with. Do NOT extract sample-level statistics from "
              "this run.")
        return 1

    # ---- the xsnp witness -------------------------------------------------
    print("\n=== XSNP witness (per hop, co-run window, ring_wr) ===")
    print("%-8s %-7s %8s %10s %12s %10s"
          % ("level", "panel", "load", "XSNP_FWD", "XSNP_NO_FWD", "XSNP_NONE"))
    for lv in LEVELS:
        for panel in ("intraC", "interC"):
            rows = load(run, "xsnp_%s_%s_ring_wr" % (panel, lv))
            if not rows:
                continue
            for tgt, lab in (("0.000", "0"), ("150.000", "150")):
                sel = [r for r in rows if r["target_bw_gib_s"] == tgt
                       and r.get("valid") == "1"]
                if not sel:
                    continue
                # Under --hit-vcore xsnp the four co_* slots keep the OFFCORE
                # set's generic names; the manifest's vcore_set says which
                # events actually ran (host_bw_lat README).
                f = st.median([float(r["co_l1_per_hop"]) for r in sel])
                nf = st.median([float(r["co_l2_per_hop"]) for r in sel])
                nn = st.median([float(r["co_l3_per_hop"]) for r in sel])
                print("%-8s %-7s %8s %10.3f %12.3f %10.3f"
                      % (lv, panel, lab, f, nf, nn))
    return 0


if __name__ == "__main__":
    sys.exit(main())
