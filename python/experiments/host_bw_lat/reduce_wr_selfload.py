#!/usr/bin/env python3
"""Reduce the P2 / P4 WRITE self-load decomposition.

Path 2 = S1 cores writing S1 DRAM; Path 4 = S1 cores writing S0 DRAM.  Both
are host_bw_lat_probe runs with --victim-op write: the probe times a CLFLUSH
+ MFENCE on one dirty line while 31 cores load the same path.

TWO PRESSURE KERNELS, AND THE FAMILY NAME IS WHICH ONE RAN.

  `wrdecomp` / `wrladder`  --pressure-dir wr, the 2026-09-02 NT-store
      pressure.  Five groups.  The pressure is a DIFFERENT opcode from the
      probe: an NT store never enters the CLFlush TOR class, so `ia_res` is
      an aggregate over two unlike request types and no bar segment built
      from it is "one write".
  `wbsmoke` / `wbladder`   --pressure-dir wb, the 2026-09-03 SELF-LOAD
      kernel (ds doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md): every
      pressure worker seeds a 64-line sub-batch dirty and flushes it back --
      the probe's own operation.  Six groups: `tor_drd` (a READ class) is
      gone and `tor_clflush` + `tor_rfo` take its place.

The wb family's extra columns are `clf_res` / `clf_ins_op` (the writeback
class window and its opcode-identity ratio), `rfo_res` / `rfo_ins_op` (the
seed's read class), and `core_ns` -- the parked-rung residual `p50 - clf_res`,
which is what finally gives the write queue bar a `Core` segment.  They are
EMPTY for the wr family, which has no such window.

REPORT clf_res AND rfo_res SEPARATELY, NEVER SUMMED.  One line pays one seed
and one flush; they are two TOR entries, not two halves of one (ds section
6.8).  The queue bar draws the flush half only.

The write probe is BIMODAL under load -- the pre-registered shape, and the
reason this reducer reports p25/p50/p75 and a stall fraction rather than a
p50 alone.  The percentiles come from the run's own sample sink
(raw_datadir/, ordered TSC ticks per pass), not from the CSV, which carries
only p50/p95/p99/mean.

Usage:  reduce_wr_selfload.py <s1mem|s0mem> [stamp] [run_prefix] [root]

`run_prefix` defaults to `wrdecomp`, the 3-point runs of 2026-09-02.  Pass
`wrladder` for the 9-rung NT version, `wbladder` for the self-load one.
`root` is where the `log/` tree lives and defaults to the repo, so a run tree
copied off the box (or a synthetic one in a test) reduces without being moved
back in.
"""
import csv, os, re, statistics as st, sys, glob, struct

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "python"))

PREFIX = sys.argv[1] if len(sys.argv) > 1 else "s1mem"
STAMP = sys.argv[2] if len(sys.argv) > 2 else "20260902"
FAM = sys.argv[3] if len(sys.argv) > 3 else "wrdecomp"
ROOT = os.path.abspath(sys.argv[4]) if len(sys.argv) > 4 else REPO
# The family name picks the group set: `wb*` families ran the self-load
# kernel, whose class windows are the writeback and the seed rather than the
# read chase's IA_MISS_DRD.  A stray tor_drd directory in a wb family would
# reduce to a column that describes nothing this kernel issues.
IS_WB = FAM.startswith("wb")
GROUPS = (["occ", "ingress", "tor_clflush", "tor_rfo",
           "torq_remote", "torq_wbq"] if IS_WB else
          ["occ", "tor_drd", "ingress", "torq_remote", "torq_wbq"])
RUNS = {g: f"log/host_bw_lat/{FAM}_{PREFIX}_{STAMP}_{g}" for g in GROUPS}
OUT = f"log/host_bw_lat/{FAM}_{PREFIX}_{STAMP}_analysis"

U = 2.3        # uncore GHz (MSR 0x620 = 0x1717)
DCLK = 2.4     # iMC DCLK GHz, DDR5-4800 assumption
LINE = 64.0
# A sample above this is "stalled": the bimodal upper mode sits at 700-1200 ns
# and the lower one at the unloaded value.  The cut is placed at 3x the PARKED
# p50 of the same run, so it is derived per run and not typed in.
STALL_MULT = 3.0


def f(r, k):
    v = r.get(k)
    try:
        return float(v) if v not in (None, "") else None
    except ValueError:
        return None


def pct(v, q):
    if not v:
        return None
    v = sorted(v)
    return v[max(0, min(len(v) - 1, int(round(q * (len(v) - 1)))))]


def vectors(run, tsc_per_ns):
    """{(target, rep): [ns, ...]} from raw_datadir's co_run passes.

    The vector name carries the sweep's order_index, and the sweep is
    SERPENTINE (odd reps ascend the target list, even reps descend), so the
    index is joined back through result.csv's own order rather than assumed --
    see the probe README.  Here the join is by matching each vector's own
    median against the row's printed p50, which is what
    python/experiments/path1_bw_lat/check_levels_xcore.py part 3b does.
    """
    out = {}
    d = os.path.join(ROOT, run, "raw_datadir")
    for p in sorted(glob.glob(os.path.join(d, "*.co_run.u32"))):
        raw = open(p, "rb").read()
        n = len(raw) // 4
        ticks = struct.unpack("<%dI" % n, raw[:4 * n])
        out[os.path.basename(p)] = [t / tsc_per_ns for t in ticks]
    return out


def in_band(v, lo, hi):
    """A gate that has no number does not pass -- it is undecided, and this
    reducer reports undecided as a failure so a missing counter can never be
    read as a clean run."""
    return v is not None and lo <= v <= hi


def fmt(v):
    return "-" if v is None else "%.3f" % v


def gates():
    print("\n-- ds section 5.2 gates, per loaded rung "
          "(G-op clf_ins/op in [0.9,1.1]; G-cas cas_wr/op in [0.9,1.2] and "
          "cas_rd/op in [0.8,1.3]; G-rfo rfo_ins/op in [0.8,1.2]) --")


def main():
    acc, ncell, nbad = {}, 0, 0
    tsc = None
    vecs = {}
    # The `occ` run's rows IN FILE ORDER.  The sample vectors are named by
    # 1-based cell index, so this list is what the index-join resolves against;
    # it must stay unfiltered (a row dropped for valid != 1 would shift every
    # later index by one).
    raw_rows = []
    for grp, d in RUNS.items():
        path = os.path.join(ROOT, d, "result.csv")
        if not os.path.exists(path):
            print("  (missing %s)" % path)
            continue
        import json
        m = json.load(open(os.path.join(ROOT, d, "manifest.json")))
        tsc = m.get("tsc_per_ns", 2.4)
        if grp == "occ":
            vecs = vectors(d, tsc)
            raw_rows = list(csv.DictReader(open(path, newline="")))
        for r in csv.DictReader(open(path, newline="")):
            ncell += 1
            if r["valid"] != "1":
                nbad += 1
                continue
            tgt = float(r["target_bw_gib_s"])
            e = acc.setdefault(tgt, {})
            nsamp = f(r, "victim_samples")
            ops = f(r, "pressure_completed_bytes") / LINE
            e.setdefault("ach_gib_s", []).append(f(r, "achieved_bw_gib_s"))
            e.setdefault("p50", []).append(f(r, "lat_p50_ns"))
            e.setdefault("p95", []).append(f(r, "lat_p95_ns"))
            # None-safe: a synthetic test tree may predate the column.
            if f(r, "lat_mean_ns") is not None:
                e.setdefault("mean", []).append(f(r, "lat_mean_ns"))
            e.setdefault("delta", []).append(f(r, "delta_p50_ns"))
            ti, to = f(r, "tor_inserts"), f(r, "tor_occupancy")
            key = {"occ": "ia_res", "tor_drd": "drd_res", "ingress": "ing_res",
                   "tor_clflush": "clf_res", "tor_rfo": "rfo_res",
                   "torq_remote": "rrq_res_s1", "torq_wbq": "wbq_res_s1"}[grp]
            if ti and to:
                e.setdefault(key, []).append(to / ti / U)
            # THE OPCODE-IDENTITY RATIO (ds section 5.2, gate G-op).  A value
            # near 1.0 says the pressure's flushes really insert into the same
            # CHA class as the probe's -- the premise the whole same-op
            # rewrite rests on.  The RFO twin (G-rfo) is the seed's witness.
            # Both are inserts per FLUSHED line, so both are meaningless on
            # the parked rung, where there is no pressure at all.
            if grp == "tor_clflush" and ti and ops > 1e5:
                e.setdefault("clf_ins_op", []).append(ti / ops)
            if grp == "tor_rfo" and ti and ops > 1e5:
                e.setdefault("rfo_ins_op", []).append(ti / ops)
            if grp == "ingress" and ti:
                e.setdefault("rej_per_ins", []).append(f(r, "cha_ev2") / ti)
            tih, toh = f(r, "tor_inserts_home"), f(r, "tor_occupancy_home")
            if grp == "torq_remote" and tih and toh:
                e.setdefault("rrq_res", []).append(toh / tih / U)
                if ops > 1e5:
                    e.setdefault("wbq_ins_op", []).append(f(r, "cha_ev3_home") / ops)
            # torq_wbq: slot0/1 are the HOME's WBQ occupancy/inserts pair --
            # the window a remote WRITE actually sits in.
            if grp == "torq_wbq" and tih and toh:
                e.setdefault("wbq_res", []).append(toh / tih / U)
                if ops > 1e5:
                    e.setdefault("wbq_ins_op2", []).append(tih / ops)
                    e.setdefault("rrq_ins_op", []).append(f(r, "cha_ev2_home") / ops)
            wi, wo = f(r, "wpq_inserts"), f(r, "wpq_occupancy")
            if wi and wo and wi > 1e6:
                e.setdefault("wpq_res_cyc", []).append(wo / wi)
            if ops > 1e5:
                for col, name in (("imc_cas_rd", "cas_rd_op"),
                                  ("imc_cas_wr", "cas_wr_op"),
                                  ("m2m_dir_lookup", "dir_lk_op"),
                                  ("m2m_dir_update", "dir_up_op")):
                    v = f(r, col)
                    if v is not None:
                        e.setdefault(name, []).append(v / ops)

    def m(e, k):
        v = e.get(k)
        return st.median(v) if v else None

    # --- the sample-level distribution, from the `occ` run's vectors --------
    parked_p50 = None
    dist = {}
    for name, ns in vecs.items():
        if not ns:
            continue
        dist[name] = ns
    # JOIN BY THE VECTOR'S OWN CELL INDEX, not by its median (fixed 2026-09-02).
    #
    # The vectors are named c<N>.<t|unpaced>.rep<R>.co_run.u32 and N is 1-BASED
    # against result.csv's 0-based row order, so vector c<N> belongs to row
    # N-1.  Verified 27/27 on both E8b ladder arms and 9/9 on the original
    # 3-point wrdecomp run, by checking that the vector's median lands within
    # 2 ns of that row's lat_p50_ns AND that the rep in the name equals the
    # row's rep.
    #
    # WHY THE OLD MEDIAN JOIN HAD TO GO.  It matched every vector whose median
    # was within +/-2 ns of a row's p50, which is unambiguous on a 3-rung run
    # and WRONG on a 9-rung one: this ladder's rungs 12.8, 25.6 and 38.4 read
    # p50 = 107, 108 and 109, so each of those rows silently pooled all three
    # rungs' samples.  It also dropped the two knee rungs entirely (p25/p75 and
    # the stall fraction came out empty at 76.7 and 89.5 GiB/s) because no
    # vector median landed within 2 ns of a p50 that was itself a median over
    # three very different reps.  The median comparison survives as an
    # ASSERTION -- a mismatch now prints rather than silently re-pooling.
    vec_med = {name: st.median(ns) for name, ns in dist.items()}
    row_vecs = {}          # csv row index -> [vector name, ...]
    join_bad = 0
    for name in dist:
        mm = re.match(r"c(\d+)\.(?:t|unpaced)\.rep(\d+)\.co_run\.u32$", name)
        if not mm:
            continue
        idx = int(mm.group(1)) - 1
        if not (0 <= idx < len(raw_rows)):
            join_bad += 1
            continue
        rr = raw_rows[idx]
        try:
            near = abs(vec_med[name] - float(rr["lat_p50_ns"])) <= 2.0
            same_rep = int(rr["rep"]) == int(mm.group(2))
        except (KeyError, TypeError, ValueError):
            near = same_rep = False
        if not (near and same_rep):
            join_bad += 1
            print("  [join] %s -> row %d: median %.1f vs p50 %s, rep %s vs %s"
                  % (name, idx, vec_med[name], rr.get("lat_p50_ns"),
                     mm.group(2), rr.get("rep")))
        row_vecs.setdefault(float(rr["target_bw_gib_s"]), []).append(name)
    if join_bad:
        print("  [join] %d vector(s) did not match their row -- see above"
              % join_bad)

    # FROZEN by the ds (section 7.3): the 2026-09-02 column set, then the five
    # the self-load kernel adds.  Nothing is removed -- a wr run reduced with
    # this script writes the same columns it always did and leaves the five
    # empty.
    COLS = ["target", "ach_gib_s", "p50", "p25", "p75", "p95", "stall_frac",
            "delta", "ia_res", "drd_res", "ing_res", "rej_per_ins",
            "rrq_res", "wbq_res", "wbq_ins_op", "wbq_ins_op2", "rrq_ins_op",
            "wpq_res_cyc", "wpq_res_ns",
            "cas_rd_op", "cas_wr_op", "dir_lk_op", "dir_up_op",
            "clf_res", "clf_ins_op", "rfo_res", "rfo_ins_op", "core_ns",
            # appended 2026-09-04 (author): the probe's MEAN latency, the
            # per-cell lat_mean_ns medianed over reps like p50; the queue-bar
            # tick reads it.
            "mean"]
    os.makedirs(os.path.join(ROOT, OUT), exist_ok=True)
    w = csv.writer(open(os.path.join(ROOT, OUT, "wr_decomp_summary.csv"),
                        "w", newline=""))
    w.writerow(COLS)
    print("run prefix=%s cells=%d invalid=%d" % (PREFIX, ncell, nbad))
    C2 = "CLF.ns" if IS_WB else "TORdrd"
    C3 = "RFO.ns" if IS_WB else "  wbq/op"
    print("%6s%8s%8s%8s%8s%9s%9s%9s%8s%8s%8s%9s%9s%9s%8s" %
          ("tgt", "ach", "p50", "p25", "p75", "p95", "stall%", "TOR.IA",
           C2, "ingr", "WBQ.hm", C3, "wpq_ns", "casW/op", "dirUP"))
    rows_for_gates = []
    order = sorted(acc, key=lambda t: t if t >= 0 else 1e9)
    if order:
        parked_p50 = m(acc[order[0]], "p50")
    for tgt in order:
        e = acc[tgt]
        p50 = m(e, "p50")
        cand = row_vecs.get(tgt, [])
        pooled = []
        for nm in cand:
            pooled += dist[nm]
        p25 = pct(pooled, 0.25)
        p75 = pct(pooled, 0.75)
        cut = (parked_p50 or 0) * STALL_MULT
        stall = (sum(1 for x in pooled if x > cut) / len(pooled)) if pooled else None
        wc = m(e, "wpq_res_cyc")
        d = {c: m(e, c) for c in COLS}
        d.update(target=tgt, p25=p25, p75=p75, stall_frac=stall,
                 wpq_res_ns=(wc / DCLK if wc else None))
        # `Core` IS THE PARKED RESIDUAL AND EXISTS ONLY THERE (ds section 7.3
        # and blind spot 6).  On the parked rung the CLFlush class holds the
        # probe and NOTHING else -- measured 2026-09-03, its TOR inserts equal
        # the victim's sample count exactly (14336 = 14336, all six reps) --
        # so p50 minus that window is what is left inside the core.  On a
        # loaded rung the same class is >99.9 % pressure, so the subtraction
        # would be the probe's median minus somebody else's mean; the cell
        # stays empty rather than carrying a number that looks like the same
        # quantity.
        #
        # THE INGRESS TERM IS NOT SUBTRACTED, and the ds section 7.3 formula
        # that included it is superseded (see that ds's revision note).  The
        # parked IRQ window is NOT the probe's: at 0 GiB/s the CHA sees 1.7 M
        # ambient IRQ inserts against the probe's 14 336, a ratio of 119, and
        # its 4.7 rejects per insert are somebody else's storm.  Subtracting
        # that 46 ns of ambient wait drove `Core` NEGATIVE (104 - 34.5 - 91.1)
        # -- an arithmetic tell that the term did not belong.  Without it the
        # two paths agree: 12.9 ns on P2 and 12.8 on P4, which is what a
        # core-side segment must look like.  The probe's own pre-TOR wait is
        # therefore inside this `Core` figure and not separable; only a
        # tid-filtered ingress window could split it.
        if tgt == 0 and d.get("clf_res") is not None and p50 is not None:
            d["core_ns"] = p50 - d["clf_res"]
        else:
            d["core_ns"] = None
        w.writerow(["" if d[c] is None else
                    ("%.4f" % d[c] if isinstance(d[c], float) else d[c])
                    for c in COLS])
        s = lambda k, wd=8, p=1: (" " * (wd - 1) + "-") if d.get(k) is None \
            else "%*.*f" % (wd, p, d[k])
        print("%6.0f%s%s%s%s%s%s%s%s%s%s%s%s%s%s" %
              (tgt, s("ach_gib_s"), s("p50"), s("p25"), s("p75"),
               s("p95", 9), ("%9.1f" % (100 * stall)) if stall is not None else "        -",
               s("ia_res", 9), s("clf_res" if IS_WB else "drd_res"),
               s("ing_res"), s("wbq_res"),
               s("rfo_res" if IS_WB else "wbq_ins_op2", 9, 1 if IS_WB else 3),
               s("wpq_res_ns", 9), s("cas_wr_op", 9, 3),
               s("dir_up_op", 8, 3)))
        rows_for_gates.append((tgt, d))
    if IS_WB:
        gates()  # after the table, so a reader sees the numbers it judges
        for tgt, d in rows_for_gates:
            if tgt == 0:
                continue                       # no pressure: no per-op ratio
            bad = []
            if not in_band(d.get("clf_ins_op"), 0.9, 1.1):
                bad.append("G-op clf_ins/op=%s" % fmt(d.get("clf_ins_op")))
            if not in_band(d.get("cas_wr_op"), 0.9, 1.2):
                bad.append("G-cas cas_wr/op=%s" % fmt(d.get("cas_wr_op")))
            if not in_band(d.get("cas_rd_op"), 0.8, 1.3):
                bad.append("G-cas cas_rd/op=%s" % fmt(d.get("cas_rd_op")))
            if not in_band(d.get("rfo_ins_op"), 0.8, 1.2):
                bad.append("G-rfo rfo_ins/op=%s" % fmt(d.get("rfo_ins_op")))
            print("  %8.1f  %s" % (tgt, "PASS" if not bad
                                   else "FAIL: " + "; ".join(bad)))
    print("\nwrote %s/wr_decomp_summary.csv" % OUT)
    if not vecs:
        print("NOTE: no raw_datadir vectors found -- p25/p75/stall are empty")


if __name__ == "__main__":
    sys.exit(main())
