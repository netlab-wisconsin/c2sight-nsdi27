#!/usr/bin/env python3
"""dcoh_set_assoc: turn a campaign's schema-5 CSVs into N*.

Design doc (the authority):  doc/specs/2026-08-24-dcoh-set-assoc-ds.zh.md
Results:                     doc/opened_issues/dcoh_set_assoc/README.md

WHAT IT COMPUTES (ds §5.2), per (hint, k, round):

    prq_ins_rung0 = chaXreq_ins_per_s at rung 0, same round, same k, same hint
    ins_per_op    = (chaXreq_ins_per_s - prq_ins_rung0) / dev_ops_per_s
    e             = clip(ins_per_op - 1, 0, 1)
    sf_evict_per_op = sf_evict_per_s / dev_ops_per_s

`e` IS THE MISSED FRACTION PER LAP -- the share of the family the DCOH did NOT
have when the device came round to it again.  Turning ins_per_op into it needs
two constants that are MEASURED FROM THIS CAMPAIGN, not assumed (ds §5.2,
amended 2026-08-24 after the smoke):

    hit_ref  ins_per_op at k = 0.  A one-line family cannot be evicted by
             anything, so whatever it costs per op IS the price of a HIT.  On
             this machine the smoke read 0 -- a DCOH hit sends no host request
             at all -- but a design where a hit still costs one insert would
             read 1, and the subtraction covers both without a flag to set.
    ipm      inserts per MISS, read off the top of the ladder: at k = 8 a small
             DCOH set misses on nearly every op, so ins_per_op plateaus at ipm.
             1 = the fill alone, 2 = fill + CleanEvict.

    e = clip((ins_per_op - hit_ref) / ipm, 0, 1)

THE ds's ORIGINAL FORMULA WAS `clip(ins_per_op - 1, 0, 1)`, which assumed the
hit costs one insert.  Under the signature this machine actually has, an
ins_per_op of 0.7 -- seven ops in ten missing, a family the DCOH is plainly
NOT holding -- would clip to e = 0 and be labelled `hit`.  Measuring the two
constants instead of assuming them is what makes the verdict independent of
which signature the IP has.

    w_est = lines * (1 - e)

is then the number of lines the DCOH held, and it is the reason this script
reports more than a bracket.  Under RANDOM replacement a cyclic scan of N > W
lines hits W/N of the time, so w_est is flat at W for every k above N* -- one
number, cross-checked at every rung.  Under LRU a cyclic scan of N > W misses
EVERY time, so e jumps to 1 and w_est collapses to 0 at the first k over
capacity.  The two shapes are not subtle, and the ladder tells them apart
without a third experiment (ds §6 E4).

THE VERDICT (ds §5.4), per (hint, k), over the rounds:

    hit(k)    every round's e <= 0.05
    thrash(k) every round's e >= 0.80

    N* = 2^k_hit, where k_hit is the largest k with hit(k) true AND hit(k')
    true for every k' < k_hit.  The answer is the INTERVAL [2^k_hit, 2^(k_hit+1)):
    a power-of-two ladder brackets N*, it does not measure it.

    lt26 -- the interval's upper bound is under 26 -- is what §1.1 actually
    asked: below 26 the device cannot fill a 25-way host SF set, whatever its
    replacement policy is.

Usage:  python3 analyze_assoc.py log/dcoh_set_assoc/assoc_YYYYMMDD_HHMM [...]
        (writes summary_assoc.csv and nstar.json into the FIRST directory)
"""
import csv
import json
import math
import os
import sys

# ds §5.4's two thresholds and G-G's rep-range bound.  They are HERE and
# nowhere else, and they were written before any number existed.
E_HIT = 0.05
E_THRASH = 0.80
GG_RANGE_MAX = 0.15
# ds §5.3 G-C / G-E.
RATE_TOL = 0.05          # achieved Mop/s within +-5 % of the target
AMBIENT_MAX = 0.05       # rung-0 PRQ rate under 5 % of the loaded rate
# The host SF's ways per set (field guide §4.1.5).  The whole question is
# whether N* can reach it.
SF_WAYS = 25

# WHICH GATE BITS VOID AN `assoc` CELL, named rather than negated (hi_sfb.h).
# Only the five that say "the traffic was not where this experiment thinks it
# was" -- the arena is on the wrong slice, the map is stale, the walker went
# off-model, or the pressure showed up on the control slice.
#
# Every OTHER bit in gate_flags is about the HOST BYSTANDER (samples, holder
# lateness, recovery, forwarding) or about the rate, and this experiment reads
# neither: the probe is scenery (ds §10 item 8) and the rate is judged here
# from dev_ops_per_s against the rung.  A blanket "any bit voids the cell"
# would have thrown away every cell whose probe had a slow window.
G_PURITY = 0x20000        # G7  the list is not on CHA X
G_MAP    = 0x40000        # G11 the PA->CHA map does not describe this machine
G_DIFF   = 0x80000        # G8  the `diff` control was not quiet
G_CONC   = 0x200000       # G10 (assoc: the elsewhere-is-quiet half only)
G_WALK   = 0x400000       # G12 the walker did not follow the golden order
GATE_INVALID = G_PURITY | G_MAP | G_DIFF | G_CONC | G_WALK

LINE = 64
GIB = float(1 << 30)

# ds §7's frozen columns, plus two APPENDED at the end (amended 2026-08-24):
# w_est, the lines the DCOH held at that rung, and hit_ref/ipm's effect is
# already inside `e`.  Appending keeps every earlier column in place.
SUMMARY_COLUMNS = [
    "hint", "k", "lines", "rate_mops", "rep", "dev_ops_per_s", "prq_ins_per_s",
    "prq_ins_rung0_per_s", "ins_per_op", "e", "sf_evict_per_op",
    "sf_hit_per_ins", "achieved_mops", "verdict", "gate_flags", "run_id",
    "w_est",
]


def fnum(row, key):
    """A CSV cell as a float, or None.  EMPTY IS NOT ZERO (ds §7): a blank
    column says the cell never programmed that counter, and a 0 there would
    claim the counter fired zero times."""
    v = row.get(key)
    if v is None or v == "":
        return None
    try:
        return float(v)
    except ValueError:
        return None


# The PMON group a pass-5 cell programs.  It is the ONLY group whose CHA X
# insert column counts the device's PRQ requests, and reading it by name is
# what keeps a pass-1 row's IRQ inserts -- the HOST probe's traffic -- out of
# the numerator.
PRQ_GROUP = "sfb_ingress_prq"


def prq_ins(row):
    """The PRQ insert rate of the slice THIS CELL AIMED AT, or None.

    Two things decide which column that is, and getting either wrong reads a
    control slice instead of the witness -- silently, because a quiet control
    looks exactly like a DCOH that held everything.

    WHICH CHA.  `cha_rel` says where the arena went: `same` puts it on CHA X,
    `diff` on CHA Y (that IS the axis).  On a `diff` cell CHA X is the control
    and reads ~0 by design, so reading it would report every rung as a hit.

    WHICH COLUMN.  ds §5.1 names `chaXreq_ins_per_s`, which is where the
    requester-side rate lands on a CROSS-SOCKET row.  `sfb_intraC` is a
    same-socket row, where X' IS X (home_interf_probe.c fills the requester
    columns only when home_sock != req_sock), so the rate is in
    `chaX_ins_per_s`.  Both are accepted, and the group name is what makes
    that safe: only a pass-5 cell counts PRQ, and a pass-1 cell's same column
    counts the HOST probe's IRQ inserts."""
    if (row.get("cha_group") or "") != PRQ_GROUP:
        return None
    if (row.get("cha_rel") or "same") == "diff":
        return fnum(row, "chaY_ins_per_s")
    v = fnum(row, "chaXreq_ins_per_s")
    return v if v is not None else fnum(row, "chaX_ins_per_s")


def rate_mops(row):
    """The rung, back in the units the device ladder is paced in.

    press_target_gib_s carries the Mop/s rung already converted to GiB/s by
    the probe (one 64 B line per op), so this undoes that rather than reading
    a second column that does not exist."""
    g = fnum(row, "press_target_gib_s")
    if g is None:
        return None
    return g * GIB / (LINE * 1e6)


def load_run(run_dir):
    """One probe invocation: its rows, plus the manifest facts a row needs."""
    csv_path = os.path.join(run_dir, "result.csv")
    man_path = os.path.join(run_dir, "manifest.json")
    if not os.path.exists(csv_path):
        return []
    man = {}
    if os.path.exists(man_path):
        try:
            with open(man_path) as f:
                man = json.load(f)
        except (ValueError, OSError):
            man = {}
    with open(csv_path, newline="") as f:
        rows = list(csv.DictReader(f))
    out = []
    for r in rows:
        if r.get("schema_version") != "5":
            continue
        # ds §10 item 9: an `assoc` CSV and an ldir_sf_busy CSV have the same
        # schema and must never be pooled.  Reading the release column is the
        # cheapest way to make that mistake impossible.
        if (r.get("press_release") or "") != "assoc":
            continue
        r["_run_id"] = os.path.basename(run_dir.rstrip("/"))
        r["_round"] = man.get("assoc_round", r["_run_id"].split("__")[0])
        r["_cha_x"] = man.get("cha_x", r.get("cha_x"))
        r["_m_full"] = man.get("m_full")
        r["_slices"] = man.get("num_of_slices")
        r["_band"] = man.get("same_set_band")
        out.append(r)
    return out


def collect(dirs):
    rows = []
    for d in dirs:
        # A campaign directory holds one sub-directory per invocation; a
        # single invocation's directory is accepted too.
        if os.path.exists(os.path.join(d, "result.csv")):
            rows += load_run(d)
            continue
        for name in sorted(os.listdir(d)):
            sub = os.path.join(d, name)
            if os.path.isdir(sub):
                rows += load_run(sub)
    return rows


def build_summary(rows):
    """One summary row per (hint, k, round, rung), with rung 0 subtracted."""
    # The rung-0 PRQ rate, keyed exactly as ds §5.2 says: same round, same k,
    # same hint.  Crossing any of those three would subtract one family's
    # ambient from another's load.
    base = {}
    for r in rows:
        mops = rate_mops(r)
        if mops is None or mops > 0.5:
            continue
        ins = prq_ins(r)
        if ins is None:
            continue
        key = (r["_round"], r.get("press_hint"), r.get("arena_lines"))
        base.setdefault(key, []).append(ins)

    out = []
    for r in rows:
        mops = rate_mops(r)
        if mops is None or mops <= 0.5:
            continue                       # rung 0 is a baseline, not a cell
        lines = r.get("arena_lines")
        hint = r.get("press_hint")
        key = (r["_round"], hint, lines)
        b = base.get(key)
        b0 = sum(b) / len(b) if b else None
        ins = prq_ins(r)
        dev = fnum(r, "dev_ops_per_s")
        evict = fnum(r, "sf_evict_per_s")

        ipo = None
        if ins is not None and dev and dev > 0:
            ipo = (ins - (b0 or 0.0)) / dev
        achieved = dev / 1e6 if dev else None

        gate = r.get("gate_flags") or "0"
        try:
            gate_i = int(gate, 0)
        except ValueError:
            gate_i = 0

        verdict = "ok"
        if ipo is None:
            # No witness: this cell ran a pass that does not program the PRQ
            # counter, or the device rate was never read.  Not a failure --
            # ds §4 runs three passes and only one of them witnesses.
            verdict = "no_witness"
        elif gate_i & GATE_INVALID:
            verdict = "invalid"
        elif achieved is not None and mops > 0 and \
                abs(achieved - mops) / mops > RATE_TOL:
            verdict = "saturated" if achieved < mops else "invalid"
        elif b0 is not None and ins and b0 > AMBIENT_MAX * ins:
            verdict = "invalid"            # G-E: a tenant was on the PRQ

        k = int(round(math.log2(float(lines)))) if lines else None
        # `e` and `w_est` need hit_ref and ipm, which are properties of the
        # WHOLE ladder -- calibrate_e() fills them in once every rung is read.
        out.append({
            "hint": hint,
            "k": k,
            "lines": lines,
            "rate_mops": "%.1f" % mops,
            "rep": r["_round"],
            "dev_ops_per_s": "" if dev is None else "%.1f" % dev,
            "prq_ins_per_s": "" if ins is None else "%.1f" % ins,
            "prq_ins_rung0_per_s": "" if b0 is None else "%.1f" % b0,
            "ins_per_op": "" if ipo is None else "%.4f" % ipo,
            "e": "",
            "_ipo": ipo,
            "sf_evict_per_op": "" if (evict is None or not dev)
                               else "%.6f" % (evict / dev),
            "sf_hit_per_ins": r.get("sf_hit_per_ins") or "",
            "achieved_mops": "" if achieved is None else "%.2f" % achieved,
            "verdict": verdict,
            "gate_flags": gate,
            "run_id": r["_run_id"],
            "w_est": "",
        })
    out.sort(key=lambda d: (d["hint"] or "", d["k"] if d["k"] is not None else -1,
                            d["rep"], d["rate_mops"]))
    return out


def median(xs):
    s = sorted(xs)
    n = len(s)
    if not n:
        return None
    return s[n // 2] if n % 2 else 0.5 * (s[n // 2 - 1] + s[n // 2])


def calibrate_e(summary):
    """Fill in `e` and `w_est` from the ladder's own two constants.

    Returns {hint: {"hit_ref":…, "ipm":…, "ipm_raw":…}}.  Both constants are
    per HINT: RdShared and RdOwn can in principle differ in what a hit costs,
    and pooling them would hide exactly that.
    """
    cal = {}
    for hint in sorted({s["hint"] for s in summary if s["hint"]}):
        rows = [s for s in summary if s["hint"] == hint and s["_ipo"] is not None
                and s["verdict"] in ("ok", "saturated")]
        if not rows:
            continue
        # hit_ref: k = 0.  ONE line cannot be evicted by anything, so its cost
        # per op is the price of a hit.  No k = 0 rung -> assume a hit is free
        # and say so, rather than silently using the ds's old constant.
        k0 = [s["_ipo"] for s in rows if s["k"] == 0]
        hit_ref = median(k0) if k0 else 0.0
        # ipm: the plateau at the top of the ladder, snapped to 1 (fill only)
        # or 2 (fill + CleanEvict).  Anything that lands between them is left
        # RAW and reported -- a half-way plateau would mean the miss cost is
        # not what this model says, and hiding that in a round() would put the
        # error straight into w_est.
        per_k = {}
        for s in rows:
            per_k.setdefault(s["k"], []).append(s["_ipo"] - hit_ref)
        ipm_raw = max((median(v) for v in per_k.values()), default=0.0)
        ipm = 2.0 if ipm_raw > 1.5 else 1.0
        # A LADDER THAT NEVER THRASHES CANNOT MEASURE ipm.  A short run -- the
        # rate control, a two-rung addendum -- tops out well below the
        # plateau, and snapping its max to 1 would silently halve every `e` it
        # reports.  Say so instead: `e` is then a LOWER BOUND on the missed
        # fraction, and cross-run comparisons must use raw ins_per_op, where
        # ipm cancels.
        cal[hint] = {"hit_ref": hit_ref, "ipm": ipm, "ipm_raw": ipm_raw,
                     "ipm_measured": ipm_raw > 1.5 or ipm_raw < 0.05,
                     "ipm_snapped": abs(ipm_raw - ipm) > 0.25}
        for s in summary:
            if s["hint"] != hint or s["_ipo"] is None:
                continue
            e = min(1.0, max(0.0, (s["_ipo"] - hit_ref) / ipm))
            s["e"] = "%.4f" % e
            if s["lines"]:
                s["w_est"] = "%.2f" % (float(s["lines"]) * (1.0 - e))
    return cal


def nstar(summary):
    """ds §5.4, per hint.  Returns the JSON body and a printable table."""
    res = {}
    for hint in sorted({s["hint"] for s in summary if s["hint"]}):
        per_k = {}
        for s in summary:
            if s["hint"] != hint or s["e"] == "":
                continue
            if s["verdict"] not in ("ok", "saturated"):
                continue
            # ds §4 addendum 1 sweeps a second rate; the ladder's verdict is
            # the 10 Mop/s one, and the 25 Mop/s rows are E6's control.
            per_k.setdefault((s["k"], s["rate_mops"]), []).append(float(s["e"]))

        rungs = sorted({rk[1] for rk in per_k})
        main = min(rungs, key=lambda x: abs(float(x) - 10.0)) if rungs else None

        klass = {}
        for (k, rate), es in sorted(per_k.items()):
            if rate != main:
                continue
            span = max(es) - min(es)
            if len(es) >= 2 and span > GG_RANGE_MAX:
                klass[k] = ("noisy", es, span)   # G-G: in the table, not the verdict
            elif all(x <= E_HIT for x in es):
                klass[k] = ("hit", es, span)
            elif all(x >= E_THRASH for x in es):
                klass[k] = ("thrash", es, span)
            else:
                klass[k] = ("partial", es, span)

        # The largest k that is `hit` with every smaller k also `hit`.  A hit
        # ABOVE a miss is not a capacity ladder -- it is a fluke or a tenant --
        # and ds §5.4 refuses to jump over the gap.
        k_hit = None
        for k in sorted(klass):
            if klass[k][0] == "hit":
                k_hit = k
            else:
                break
        entry = {
            "k_hit": k_hit,
            "nstar_lo": (1 << k_hit) if k_hit is not None else None,
            "nstar_hi": (1 << (k_hit + 1)) if k_hit is not None else None,
            "lt26": (None if k_hit is None else (1 << (k_hit + 1)) <= SF_WAYS + 1),
            "rate_mops": main,
            "per_k": {str(k): {"verdict": v, "e": es, "range": span}
                      for k, (v, es, span) in sorted(klass.items())},
        }
        res[hint] = entry
    return res


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    dirs = argv[1:]
    rows = collect(dirs)
    if not rows:
        print("no `assoc` rows found under: %s" % " ".join(dirs))
        return 1

    summary = build_summary(rows)
    cal = calibrate_e(summary)
    out_dir = dirs[0]
    sum_path = os.path.join(out_dir, "summary_assoc.csv")
    with open(sum_path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=SUMMARY_COLUMNS, extrasaction="ignore")
        w.writeheader()
        for s in summary:
            w.writerow(s)

    res = nstar(summary)
    # THE INDEPENDENT WITNESS, and the one that needs no model at all (ds §6
    # E8).  At k >= 5 the family puts 32 or more lines of ONE 25-way host SF
    # set in front of the device.  If the DCOH had ever held 26 of them, that
    # set would have been over its ways and SF_EVICTION would have fired.  A
    # flat zero there answers §1.1 without assuming anything about what a miss
    # costs -- which is what w_max, and every ins/op-derived number, does.
    for hint in res:
        ev = [(s["k"], float(s["sf_evict_per_op"])) for s in summary
              if s["hint"] == hint and s["sf_evict_per_op"]
              and s["k"] is not None and s["k"] >= 5]
        res[hint]["sf_evict_per_op_k5plus_max"] = max((v for _, v in ev),
                                                      default=None)
        res[hint]["sf_evict_rungs_k5plus"] = len(ev)
    for hint, c in cal.items():
        if hint in res:
            res[hint]["hit_ref"] = c["hit_ref"]
            res[hint]["inserts_per_miss"] = c["ipm"]
            res[hint]["inserts_per_miss_raw"] = c["ipm_raw"]
            res[hint]["inserts_per_miss_measured"] = c["ipm_measured"]
            # w_est per k, median over the rounds: flat = random replacement
            # with that many ways; collapsing to 0 = LRU over a cyclic scan.
            per_k_w = {}
            for s in summary:
                if s["hint"] == hint and s["w_est"] and \
                        s["verdict"] in ("ok", "saturated"):
                    per_k_w.setdefault(str(s["k"]), []).append(float(s["w_est"]))
            res[hint]["w_est_per_k"] = {k: median(v)
                                        for k, v in sorted(per_k_w.items())}
            # THE RESIDENCY CEILING, read off the rungs ABOVE the knee, and
            # its SHAPE, which is the part that says what structure produced
            # it.  Below the knee every line fits and w_est is just the arena
            # size, which says nothing.  Above it:
            #
            #   FLAT      one DCOH set, w_est ways, random replacement.  Every
            #             rung re-measures the same number.
            #   RISING    the family spreads over MORE DCOH sets as it grows,
            #             because the DCOH's index uses address bits this
            #             family leaves free.  The capacity available to one
            #             host SF set is then the PLATEAU, not any single
            #             rung, and w_max is that plateau.
            #   FALLING to 0  LRU over a cyclic scan (ds §5.2).
            #
            # w_max is what §1.1 needs either way: it is the most lines of ONE
            # host SF set the DCOH was ever holding at once.
            kh = res[hint]["k_hit"]
            above = [(int(k), v) for k, v in res[hint]["w_est_per_k"].items()
                     if kh is not None and int(k) > kh]
            above.sort()
            vals = [v for _, v in above]
            res[hint]["w_max"] = max(vals) if vals else None
            res[hint]["w_span"] = (max(vals) - min(vals)) if len(vals) > 1 else None
            if len(vals) < 2 or not max(vals):
                res[hint]["w_trend"] = None
            elif (max(vals) - min(vals)) / max(vals) <= 0.15:
                res[hint]["w_trend"] = "flat"
            elif vals[-1] < vals[0] * 0.5:
                res[hint]["w_trend"] = "falling"
            else:
                res[hint]["w_trend"] = "rising"
            res[hint]["max_resident_lt_sf_ways"] = (
                None if res[hint]["w_max"] is None
                else res[hint]["w_max"] < SF_WAYS + 1)
    ns_path = os.path.join(out_dir, "nstar.json")
    with open(ns_path, "w") as f:
        json.dump(res, f, indent=2, sort_keys=True)
        f.write("\n")

    # ---- the printed report ------------------------------------------------
    cha = {r["_cha_x"] for r in rows}
    mfull = {r["_m_full"] for r in rows if r["_m_full"] is not None}
    slices = {r["_slices"] for r in rows if r["_slices"] is not None}
    print("=== dcoh_set_assoc: %d assoc cells from %s" % (len(rows), " ".join(dirs)))
    print("    CHA X %s   m_full %s   NUM_OF_SLICES %s"
          % (sorted(cha), sorted(mfull), sorted(slices)))
    if len(cha) > 1:
        print("    [warn] more than one CHA X in this campaign: the k ladder is"
              " only a ladder inside ONE slice (ds §10 item 1).  Split the"
              " directories and re-run this script per CHA.")
    print()
    for hint, entry in sorted(res.items()):
        print("--- hint %s   (rung %s Mop/s)" % (hint, entry["rate_mops"]))
        print("      hit costs %.3f insert/op, a miss costs %.2f (raw %.3f)"
              % (entry.get("hit_ref", 0.0), entry.get("inserts_per_miss", 1.0),
                 entry.get("inserts_per_miss_raw", 0.0)))
        if not entry.get("inserts_per_miss_measured", True):
            print("      [warn] this ladder never reaches the thrash plateau,"
                  " so the miss cost is ASSUMED, not measured.  `e` and w_est"
                  " below are a lower bound; compare runs on raw ins_per_op,"
                  " where the constant cancels.")
        print("      k  lines  verdict   e per round                w_est")
        w_per_k = entry.get("w_est_per_k", {})
        for k in sorted(entry["per_k"], key=int):
            d = entry["per_k"][k]
            w = w_per_k.get(k)
            print("    %3s  %5d  %-8s  %-24s  %s"
                  % (k, 1 << int(k), d["verdict"],
                     " ".join("%.3f" % x for x in d["e"]),
                     "-" if w is None else "%.2f" % w))
        if entry.get("w_max") is not None:
            trend = entry.get("w_trend") or "?"
            print("      most lines held at once: %.2f   (w_est is %s above the"
                  " knee)" % (entry["w_max"], trend))
            print("        MODEL-DEPENDENT: w_est assumes every miss costs"
                  " exactly %.0f inserts.  At k = 8 a 1%% error in e moves it"
                  " by %.1f lines, so read the trend, not the last digit."
                  % (entry.get("inserts_per_miss", 1.0), 256 / 100.0))
            if trend == "rising":
                print("        rising = this family spans several DCOH sets;"
                      " the plateau is the capacity, not any one rung")
            elif trend == "flat":
                print("        flat = one DCOH set of %.0f ways, re-measured at"
                      " every rung" % round(entry["w_max"]))
            elif trend == "falling":
                print("        falling toward 0 = LRU over a cyclic scan, not a"
                      " capacity (ds §5.2)")
        if entry["k_hit"] is None:
            print("    N* : NOT BRACKETED -- k = 0 itself is not a hit.")
            print("         ds §6's head anti-expectation: check the pattern"
                  " (pressure wrap, hint rewriting) before the geometry.")
        else:
            print("    N* in [%d, %d)   (k_hit = %d)"
                  % (entry["nstar_lo"], entry["nstar_hi"], entry["k_hit"]))
            if entry["lt26"]:
                print("         -> the interval is under the host SF's %d"
                      " ways: the device CANNOT fill one SF set"
                      " (ds §1.1, §11 row 1)." % SF_WAYS)
            elif entry["nstar_lo"] >= 32:
                print("         -> at or above 32: the device CAN fill an SF"
                      " set (ds §11 row 3).")
            else:
                print("         -> the interval straddles %d, so §1.1 is NOT"
                      " decided; ds §11 row 2's refinement is next." % SF_WAYS)
        ev_max = entry.get("sf_evict_per_op_k5plus_max")
        nev = entry.get("sf_evict_rungs_k5plus") or 0
        if ev_max is not None:
            print("      SF_EVICTION at k >= 5 (>= 32 lines in a %d-way set),"
                  " %d rungs: max %.2e per device op" % (SF_WAYS, nev, ev_max))
            if ev_max < 0.01:
                print("        -> the host SF never picked a victim.  It could"
                      " not have held 26 of these lines at once, and this"
                      " witness assumes NOTHING about what a miss costs.")
        print()
    print("wrote %s" % sum_path)
    print("wrote %s" % ns_path)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
