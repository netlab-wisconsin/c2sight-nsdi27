#!/usr/bin/env python3
"""dcoh_geometry: turn a campaign's result.csv files into the DCOH geometry.

Design doc (the authority):  doc/specs/2026-08-24-dcoh-geometry-ds.zh.md
Results:                     doc/opened_issues/dcoh_geometry/README.md

Every verdict of the spec lives HERE and nowhere else (spec §8, amended
2026-08-24: the C side only builds families and writes raw rows).

    t_op      = cycles * 2.5 ns / times                       (§5.2)
    t_hit     = median warm t_op of calib0 over rounds
    t_cold    = median cold t_op of calib0 over rounds
    miss_raw  = t_warm - t_hit >= 0.05 * (t_cold - t_hit)      (triple only, §2)
    T*        = highest sliding triple with miss_raw in EVERY round (literally,
                §5.4): no cross-round agreement on "first missing", each
                candidate triple is checked in isolation
    bitscan   = each flip family's t_op (§3.4, amended 2026-08-24 for the
                8-line redesign, amended AGAIN 2026-08-25 to drop clustering
                entirely) classified against TWO MEASURED REFERENCES, never a
                moving cluster centre: `t_k = t(F(T*))` (kernel level -- F(T*)
                is already 8-lines-in-one-bucket, the same shape a kernel
                bit's F_b has) and `t_b = t_hit` (bucket level -- a bucket
                bit's F_b is two 4-line buckets, all hits).  Nearer `t_k` =>
                `kernel`, nearer `t_b` => `bucket`, >= 1/3 of (t_k - t_b) from
                BOTH => `ambiguous` (the old anchored two-medoid split could
                merge a handful of bucket bits together with an outlier or two
                sitting between the levels, mislabelling the outliers
                `bucket` -- a fixed reference pair cannot be dragged off its
                true value that way).  G-G failing (see below) makes the
                whole bitscan `unseparable` (no bucket/kernel verdicts)
    e         = clip((t_op - t_hit) / (t_thrash - t_hit), 0, 1), t_thrash = H6
                (§5.2); NaN-safe when t_thrash is unknown
    pairscan  = same two references: nearer `t_k` => `folded`, nearer `t_b`
                => `independent`
    G-D       = the nc control (§5.3, amended 2026-08-24 final review): the
                run-wide median of nc warm t_op over every nc cell (calib0,
                triple, bitscan, ladder, wayscan -- pairscan never runs nc,
                exempt); a family/round whose nc twin falls outside +-5% of
                that median is `invalid` on BOTH shared and owned for that
                round -- excluded from bitscan/pairscan classification,
                ladder's per_k, wayscan's per_n and pick_tstar.  Recorded as
                `invalid_cells` and the informational flag `nc_unflat`
    G-I       = a bit/pair/wayscan-N/ladder-rung cell whose three rounds
                disagree too much (raw t_op range / reference gap for
                bitscan & pairscan -- amended 2026-08-25: normalised by
                `t_k - t_b`, not a cluster gap -- e range for ladder &
                wayscan) is `noisy`: excluded from bucket_bits / kernel_bits
                / K* / the folded graph; a noisy wayscan N never counts as a
                hit; a noisy ladder rung 2, 3 or 6 (recorded in `noisy_k`;
                amended 2026-08-25 -- rung 4 dropped, rung 2 added, see
                below) still lets t_thrash/e_ref_thrash/e_ref_hit get
                computed, but flags `unseparable` (§5.3 G-I)
    G-G       = separation gate, both halves required: `e_ref_thrash -
                e_ref_hit >= SEP_MIN` (the ladder half) AND the bitscan
                references' gap converted to e, `(t_k - t_b) / (t_thrash -
                t_hit) >= SEP_MIN` (the bitscan half; amended 2026-08-25:
                before the ladder has run, t_thrash is unknown -- falls back
                to `t_k > t_b` and `t_k - t_b >= MISS_RAW_FRAC * (t_cold -
                t_hit)`, the same scale `miss_raw` uses -- judged INSIDE
                `bit_verdicts` now, not as a separate post-hoc check); either
                failing sets `unseparable`, and `flags` additionally records
                WHICH half via `unseparable_bitscan` / `unseparable_ladder`
                (§5.3 G-G)
    G-T       = T* existence/uniqueness; amended 2026-08-24 final review with
                a third clause: the ladder's own e(H_3) must ALSO read as a
                miss (>= HIT_E) -- if it does not, T* disagrees with the
                ladder's yardstick, flag `tstar_ladder_disagrees` +
                `unseparable`
    G-C       = hit calibration, two independent halves (spec 5.3, amended
                2026-08-24 final review): the calib0 half is judged by
                `gc_calib_ok()` / `--emit gc` and enforced by the RUNNER (a
                STOP, not an analyzer verdict) -- recorded here only as the
                informational `gc_ok` key; the wayscan half is judged on RAW
                warm t_op for N in {1, 2, 4} (never through t_thrash/e, so a
                missing t_thrash cannot manufacture a false
                `fallback_needed`) and DOES drive the `fallback_needed`
                verdict
    G-J       = a campaign missing any of the six phases' `ok` rows, or whose
                K* falls short of 6 bits, is `incomplete` (§5.3 G-J)
    rank      = components of the folded graph over the bucket bits
    W         = largest N whose every round has e <= 0.05, with all smaller N
                too; amended 2026-08-24 final review: a `noisy` N that breaks
                the walk, WHEN a larger N later in the run still hits, makes
                W genuinely undetermined (`None` / JSON `null`, flag
                `noisy_w`) rather than silently reporting the walked floor --
                and `cap_mismatch` is never raised from a `None` W
    cap_check = W * 2**rank  (must be 4096); `null` when W is `None`, gated
                on `rank > 0` so an empty bucket-bit list (already covered by
                another verdict) cannot manufacture a spurious cap_mismatch
    verdict   = first of no_kernel_triple > incomplete > fallback_needed >
                unseparable > nonlinear > cap_mismatch > consistent that holds
                (§5.4); `flags` in geometry.json lists every condition that
                holds, not just the winner
    E8        = the measured g applied to dcoh_set_assoc's family masks,
                JUDGED (amended 2026-08-24 final review) by `assoc_judge()`:
                every k <= 2 must fit, k = 3 must NOT fit, n_buckets must be
                non-decreasing in k -- flag `assoc_ok` / `assoc_fail`

Usage:
    python3 analyze_geometry.py <campaign_dir> [--hint shared]
    python3 analyze_geometry.py <campaign_dir> --emit tstar|kernel-bits|bucket-bits|gc --hint shared
    python3 analyze_geometry.py <campaign_dir> --assoc-masks masks.txt --assoc-base 0x21c0000000
"""
import argparse
import csv
import json
import math
import os
import sys

NS_PER_CYCLE = 2.5          # TGEN_TIMER_HZ = 400 MHz (include/device/traffic_generator.h)
HIT_E = 0.05                # spec §5.4 hit(N)
MISS_RAW_FRAC = 0.05        # spec §2 miss_raw
SEP_MIN = 0.15              # spec §5.3 G-G, in e units
AMBIG_FRAC = 1.0 / 3.0      # spec §3.4
ROUND_RANGE = 0.15          # spec §5.3 G-I
NC_FLAT_FRAC = 0.05         # spec §5.3 G-D, +-5 % of the run-wide nc median
CAPACITY = 4096              # dcoh_allocation_rate_and_eviction §7 (input, not a result)
LADDER_KMAX = 6
KERNEL_NEEDED = 6

PHASES = ("calib0", "triple", "bitscan", "ladder", "pairscan", "wayscan")
NC_PHASES = ("calib0", "triple", "bitscan", "ladder", "wayscan")   # pairscan never runs nc (G-D exempt)
# spec §5.4 "verdict 的优先级" (2026-08-24 实现时定)
VERDICT_ORDER = ("no_kernel_triple", "incomplete", "fallback_needed",
                  "unseparable", "nonlinear", "cap_mismatch")


# ---- rows ------------------------------------------------------------------
def load_rows(campaign_dir):
    rows = []
    for sub in sorted(os.listdir(campaign_dir)):
        p = os.path.join(campaign_dir, sub, "result.csv")
        if not os.path.isfile(p):
            continue
        with open(p, newline="") as fh:
            for r in csv.DictReader(fh):
                r["_dir"] = sub
                rows.append(r)
    return rows


def ok(r):
    return r.get("gate_flags", "ok") == "ok"


def t_op(r):
    times = int(r["times"])
    return int(r["cycles"]) * NS_PER_CYCLE / times if times else float("nan")


def median(xs):
    xs = sorted(xs)
    n = len(xs)
    if n == 0:
        return float("nan")
    return xs[n // 2] if n % 2 else 0.5 * (xs[n // 2 - 1] + xs[n // 2])


def sel(rows, hint, phase, family=None, launch=None, rnd=None):
    out = []
    for r in rows:
        if r["hint"] != hint or r["phase"] != phase or not ok(r):
            continue
        if family is not None and r["family"] != family:
            continue
        if launch is not None and r["launch"] != launch:
            continue
        if rnd is not None and int(r["round"]) != rnd:
            continue
        out.append(r)
    return out


def rounds_of(rows, hint, phase):
    return sorted({int(r["round"]) for r in rows if r["hint"] == hint and r["phase"] == phase})


def warm_by_round(rows, hint, phase, family, bad=None):
    """{round: t_op of the warm launch} (wayscan: median over laps >= 1).

    `bad`, when given, is the G-D exclusion set (spec §5.3, amended
    2026-08-24 final review): a set of (phase, family, round) tuples whose nc
    twin fell outside +-5% of the run-wide nc median.  Those rounds are
    dropped here -- the ONE choke point every downstream reader (bit_verdicts,
    ladder, wayscan_w, pick_tstar) goes through -- EXCEPT calib0 itself, which
    reads rows directly via calib() and is not part of G-D's exclusion list.
    """
    out = {}
    for rnd in rounds_of(rows, hint, phase):
        if bad and (phase, family, rnd) in bad:
            continue
        if phase == "wayscan":
            xs = [t_op(r) for r in sel(rows, hint, phase, family, "lap", rnd) if int(r["lap"]) >= 1]
        else:
            xs = [t_op(r) for r in sel(rows, hint, phase, family, "warm", rnd)]
        if xs:
            out[rnd] = median(xs)
    return out


def cold_by_round(rows, hint, phase, family):
    """{round: t_op of the cold launch}, for a rung/family outside calib0
    (item 14: ladder.csv's t_cold_ns column -- the rung's OWN cold launch
    median, not calib0's C0 value)."""
    out = {}
    for rnd in rounds_of(rows, hint, phase):
        xs = [t_op(r) for r in sel(rows, hint, phase, family, "cold", rnd)]
        if xs:
            out[rnd] = median(xs)
    return out


def _phase_present(rows, hint, phase):
    """G-J: does this phase have at least one gate-clean row for this hint?"""
    return any(r["hint"] == hint and r["phase"] == phase and ok(r) for r in rows)


# ---- G-D: the nc control (spec §5.3, amended 2026-08-24 final review) -----
def _nc_pool(rows):
    """Every nc warm t_op value across calib0/triple/bitscan/ladder/wayscan
    (one value per (phase, family, round) nc cell).  pairscan is exempt: it
    never runs nc (spec: "pairscan 不跑 nc，免判")."""
    vals = []
    for phase in NC_PHASES:
        fams = sorted({r["family"] for r in sel(rows, "nc", phase)})
        for f in fams:
            vals.extend(warm_by_round(rows, "nc", phase, f).values())
    return vals


def nc_invalid_cells(rows):
    """G-D: a family/round whose nc twin's warm t_op falls outside +-5% of
    the run-wide nc median is invalid for BOTH shared and owned -- the
    harness is sensitive to that address pattern, so nothing about it can be
    trusted for either hint.  Returns a set of (phase, family, round)
    excluded from every downstream reader (see warm_by_round / pick_tstar)."""
    pool = _nc_pool(rows)
    med = median(pool)
    bad = set()
    if not pool or math.isnan(med) or med == 0:
        return bad
    for phase in NC_PHASES:
        fams = sorted({r["family"] for r in sel(rows, "nc", phase)})
        for f in fams:
            for rnd, t in warm_by_round(rows, "nc", phase, f).items():
                if abs(t - med) > NC_FLAT_FRAC * med:
                    bad.add((phase, f, rnd))
    return bad


# ---- calibration -------------------------------------------------------------
def calib(rows, hint):
    warm = [t_op(r) for r in sel(rows, hint, "calib0", "C0", "warm")]
    cold = [t_op(r) for r in sel(rows, hint, "calib0", "C0", "cold")]
    return median(warm), median(cold)


def gc_calib_ok(t_hit, t_cold):
    """G-C calib0 half (spec §5.3): t_hit must read strictly below half of
    t_cold.  NaN (calib0 absent, or every one of its rows gate-flagged) reads
    as fail, never as ok -- matches --emit gc / the runner's post-calib0
    STOP."""
    if isinstance(t_hit, float) and math.isnan(t_hit):
        return False
    if isinstance(t_cold, float) and math.isnan(t_cold):
        return False
    return t_hit < t_cold / 2


def gc_wayscan_ok(rows, hint, t_cold):
    """G-C wayscan half (spec §5.3, amended 2026-08-24 final review):
    judged on RAW warm t_op for N in {1, 2, 4} -- median over laps >= 1,
    median over rounds -- never through t_thrash/e, so a missing/NaN
    t_thrash cannot manufacture a false `fallback_needed`.  Undecidable (none
    of N = 1, 2, 4 present) reads as True: G-J's `incomplete` covers a
    missing wayscan phase, this gate must not also fire for it."""
    if t_cold is None or (isinstance(t_cold, float) and math.isnan(t_cold)):
        return True
    for n in (1, 2, 4):
        t = _median_over_rounds(rows, hint, "wayscan", "W%d" % n)
        if t is None:
            continue
        if not (t < t_cold / 2):
            return False
    return True   # every present N passed, or none were present (undecidable)


def miss_raw(t_warm, t_hit, t_cold):
    return (t_warm - t_hit) >= MISS_RAW_FRAC * (t_cold - t_hit)


def triple_bits(name):
    return [int(x) for x in name[1:].split(".")]


def pick_tstar(rows, hint, t_hit, t_cold, bad=None):
    """spec §5.4, literally: the highest-bit sliding triple T such that F(T)'s
    miss_raw holds in EVERY round.  Each candidate is checked in isolation --
    there is no cross-round "first missing index" to agree on.  `bad` (G-D)
    treats an excluded round as missing data: it cannot confirm miss_raw, so
    that candidate does not qualify on that round alone."""
    rounds = rounds_of(rows, hint, "triple")
    if not rounds:
        return None
    fams = sorted({r["family"] for r in sel(rows, hint, "triple") if r["family"].startswith("T")},
                  key=lambda n: -triple_bits(n)[0])
    for f in fams:
        all_miss = True
        for rnd in rounds:
            if bad and ("triple", f, rnd) in bad:
                all_miss = False
                break
            xs = [t_op(r) for r in sel(rows, hint, "triple", f, "warm", rnd)]
            if not xs or not miss_raw(median(xs), t_hit, t_cold):
                all_miss = False
                break
        if all_miss:
            return triple_bits(f)
    return None


def _round_spread_ratio(d, sep):
    """G-I for bitscan/pairscan: three rounds' raw t_op range, normalised by
    the reference gap t_k - t_b (no t_thrash exists yet at this point in the
    pipeline).  Returns 0.0 (never noisy) when there isn't enough data or a
    valid sep to judge by."""
    if len(d) < 2 or sep is None or math.isnan(sep) or sep <= 0:
        return 0.0
    vals = list(d.values())
    return (max(vals) - min(vals)) / sep


# ---- bitscan/pairscan classification against two measured references
# (spec 3.4, amended 2026-08-25 twice: first for the 8-line redesign, then
# again to DROP clustering entirely -- with few bucket bits and a stray
# outlier or two between the two levels, the anchored two-medoid split could
# merge the outliers into the bucket cluster and mislabel them `bucket`; a
# fixed reference pair has no such failure mode, since it never moves in
# response to what it is classifying) -----------------------------------
def bit_verdicts(rows, hint, tstar, t_hit, t_cold, t_thrash, bad=None):
    """spec 3.4 + G-G + G-I + G-J, merged.  Two references, both MEASURED,
    neither is a moving cluster centre:
      t_k = t(F(T*))  -- the triple's own warm median.  F(T*) is already an
             8-lines-in-one-bucket family, and a kernel bit's F_b is the SAME
             shape, so it reads at t_k under ANY replacement policy (LRU or
             random).
      t_b = t_hit  -- calib0's warm median.  A bucket bit splits F_b into two
             4-line buckets, all hits, so it reads at t_b.
    Each F_b (median t_op over rounds) is classified by which reference it is
    nearer: `kernel` near t_k, `bucket` near t_b, `ambiguous` when its
    distance to BOTH is >= AMBIG_FRAC * (t_k - t_b) -- spec 3.4's "kernel 位
    很少、又有几个落在两参考之间的离群点" failure mode this replaces the old
    two-medoid split to avoid: a fixed reference cannot be dragged off its
    true value by an outlier the way a cluster centroid can.

    Returns (verdicts, t_b, t_k, ok_refs):
      verdicts  {bit: (t_op_ns, 'bucket'|'kernel'|'ambiguous'|'noisy')}
      t_b, t_k  the two references (NaN-safe), in this order so downstream
                callers (pair_verdicts, write_tables) are unchanged from the
                clustering-era code
      ok_refs   G-G's bitscan half (spec 5.3 G-G): once t_thrash is known,
                (t_k - t_b) / (t_thrash - t_hit) >= SEP_MIN; before the
                ladder has run (t_thrash is NaN -- e.g. a `--smoke` campaign)
                fall back to the SAME scale `miss_raw` uses: t_k > t_b and
                (t_k - t_b) >= MISS_RAW_FRAC * (t_cold - t_hit).  False means
                every bit reads `ambiguous` and the caller must flag
                `unseparable` -- no bucket/kernel lists.
    `bad` (G-D, spec 5.3): rounds excluded because their nc twin fell outside
    +-5% of the run-wide nc median -- a family excluded in every round simply
    never enters `vals` (it disappears from the verdicts, rather than being
    classified on partial data).
    """
    tname = "T%d.%d.%d" % tuple(tstar)
    t_ref = warm_by_round(rows, hint, "triple", tname, bad)
    if not t_ref:
        return {}, float("nan"), float("nan"), False
    t_k = median(t_ref.values())
    t_b = t_hit

    if not (isinstance(t_thrash, float) and math.isnan(t_thrash)) and t_thrash > t_hit:
        sep_e = ((t_k - t_b) / (t_thrash - t_hit)
                 if not (math.isnan(t_k) or math.isnan(t_b)) else float("nan"))
        ok_refs = (not math.isnan(sep_e)) and sep_e >= SEP_MIN
    else:
        ok_refs = (not math.isnan(t_k) and not math.isnan(t_b) and not math.isnan(t_cold)
                   and t_k > t_b and (t_k - t_b) >= MISS_RAW_FRAC * (t_cold - t_hit))

    fams = sorted({r["family"] for r in sel(rows, hint, "bitscan")
                   if r["family"].startswith("b") and "^" not in r["family"]})
    vals, per_round = {}, {}
    for f in fams:
        d = warm_by_round(rows, hint, "bitscan", f, bad)
        if d:
            vals[f] = median(d.values())
            per_round[f] = d

    if not ok_refs:
        out = {int(f[1:]): (t, "ambiguous") for f, t in vals.items()}
        return out, t_b, t_k, False

    sep = t_k - t_b   # positive: both branches above require t_k > t_b
    out = {}
    for f, t in vals.items():
        b = int(f[1:])
        d_k, d_b = abs(t - t_k), abs(t - t_b)
        if min(d_k, d_b) >= AMBIG_FRAC * sep:
            verdict = "ambiguous"
        else:
            verdict = "kernel" if d_k < d_b else "bucket"
        if _round_spread_ratio(per_round.get(f, {}), sep) > ROUND_RANGE:
            verdict = "noisy"
        out[b] = (t, verdict)
    return out, t_b, t_k, True


# ---- ladder, e, pairs, rank, W ------------------------------------------------------
def e_of(t, t_hit, t_thrash):
    """clip((t - t_hit) / (t_thrash - t_hit), 0, 1); NaN-safe (spec §5.2): a
    NaN t, or a t_thrash that is NaN or not strictly above t_hit, yields NaN
    rather than silently reading as a hit (e = 0.0)."""
    if t is None or (isinstance(t, float) and math.isnan(t)):
        return float("nan")
    if not (t_thrash > t_hit):
        return float("nan")
    return min(1.0, max(0.0, (t - t_hit) / (t_thrash - t_hit)))


def _median_over_rounds(rows, hint, phase, family, bad=None):
    d = warm_by_round(rows, hint, phase, family, bad)
    return median(d.values()) if d else None


def ladder(rows, hint, t_hit, bad=None):
    """spec §5.2 (t_thrash/e_ref_thrash/e_ref_hit) + G-I on ladder rungs
    (round-2 review): rung k's noise is its three-round e spread (via e_of,
    against the SAME t_thrash the ladder itself defines) exceeding
    ROUND_RANGE.  Rung LADDER_KMAX is special: e_of's clip at 1.0 would hide
    part of its true spread (it's the rung whose median DEFINES t_thrash, so
    one round can legitimately read above the median) -- for k ==
    LADDER_KMAX use the UNCLIPPED ratio (t - t_hit) / (t_thrash - t_hit)
    instead, same normalisation, no clip.  `bad` (G-D) drops nc-unflat rounds
    the same way warm_by_round does everywhere else.

    2026-08-25 amendment (spec §2, §5.2): e_ref_thrash = e(H_3) = e(F(T*)),
    the reference for "8 lines stuck in one bucket"; e_ref_hit = e(H_2), the
    reference for "4 lines in one bucket" (W >= 4 => hit).  H_4 is no longer
    a reference point -- the 16-vs-8-line pair it used to distinguish
    (e_ref1/e_ref2) collapsed under LRU replacement (see the spec's
    2026-08-25 note).  Returns (t_thrash, e_ref_thrash, e_ref_hit, per_k,
    noisy_k)."""
    per_k, per_k_rounds = {}, {}
    for k in range(LADDER_KMAX + 1):
        d = warm_by_round(rows, hint, "ladder", "H%d" % k, bad)
        if d:
            per_k[k] = median(d.values())
            per_k_rounds[k] = d
    t_thrash = per_k.get(LADDER_KMAX, float("nan"))
    e_ref_thrash = e_of(per_k.get(3, float("nan")), t_hit, t_thrash)
    e_ref_hit = e_of(per_k.get(2, float("nan")), t_hit, t_thrash)

    noisy_k = []
    denom = t_thrash - t_hit if not (isinstance(t_thrash, float) and math.isnan(t_thrash)) else float("nan")
    for k, d in per_k_rounds.items():
        if len(d) < 2:
            continue
        if k == LADDER_KMAX:
            if math.isnan(denom) or denom <= 0:
                continue
            es = [(t - t_hit) / denom for t in d.values()]
        else:
            es = [e_of(t, t_hit, t_thrash) for t in d.values()]
            if any(math.isnan(e) for e in es):
                continue
        if (max(es) - min(es)) > ROUND_RANGE:
            noisy_k.append(k)
    return t_thrash, e_ref_thrash, e_ref_hit, per_k, sorted(noisy_k)


def pair_verdicts(rows, hint, t_b, t_k):
    """spec 3.4 (amended 2026-08-25: two measured references, no clustering
    -- see bit_verdicts): `bit(b1) ^ bit(b2)` folds onto the same index line
    as a kernel bit iff it stays in one bucket, reading near t_k (`folded`);
    otherwise it splits into two buckets and reads near t_b (`independent`).
    pairscan is G-D-exempt (it never runs nc), so no `bad` parameter here --
    see nc_invalid_cells.  (2026-08-24 final review, item 17: the `tstar`
    parameter this used to take was unused -- the classification only needs
    the two references -- dropped.)"""
    out = {}
    bucket_med, kernel_med = t_b, t_k
    sep = kernel_med - bucket_med if not (math.isnan(bucket_med) or math.isnan(kernel_med)) else float("nan")
    for f in {r["family"] for r in sel(rows, hint, "pairscan") if "^" in r["family"]}:
        d = warm_by_round(rows, hint, "pairscan", f)
        if not d:
            continue
        t = median(d.values())
        a, b = (int(x[1:]) for x in f.split("^"))
        d_b, d_k = abs(t - bucket_med), abs(t - kernel_med)
        if not math.isnan(sep) and sep > 0 and min(d_b, d_k) >= AMBIG_FRAC * sep:
            v = "ambiguous"
        else:
            v = "folded" if d_k < d_b else "independent"
        if _round_spread_ratio(d, sep) > ROUND_RANGE:
            v = "noisy"
        out[(min(a, b), max(a, b))] = (t, v)
    return out


def rank_of(bucket_bits, folded_pairs):
    parent = {b: b for b in bucket_bits}

    def find(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    for a, b in folded_pairs:
        if a in parent and b in parent:
            parent[find(a)] = find(b)
    groups = {}
    for b in bucket_bits:
        groups.setdefault(find(b), []).append(b)
    gs = [sorted(g) for g in groups.values()]
    return len(gs), sorted(gs)


def wayscan_w(rows, hint, t_hit, t_thrash, bad=None):
    """per_n[n] = {'e_by_round', 'hit', 'noisy'}: G-I marks a wayscan N
    `noisy` when its three rounds' e range exceeds ROUND_RANGE, and a noisy
    N never counts as a hit even if every round happened to read <= HIT_E.

    W (spec §5.4, amended 2026-08-24 final review): walk N = 1, 2, 3, ... up
    the consecutive-hit chain as before, until the first N that is not a
    hit -- call it `break_n`.  If `break_n` is itself noisy AND some LARGER
    N later in the same run DOES hit, the noisy reading is genuinely
    ambiguous (it might have hit too, which would put the true W above the
    walked floor), so W is undetermined: return `None` and `noisy_w = True`.
    If nothing beyond `break_n` ever hits, the walked floor is the answer
    regardless of what `break_n` itself really was, so W stays that floor.

    No wayscan rows at all for this hint (e.g. a `--smoke` campaign, which
    only runs calib0/triple/bitscan) is a THIRD, distinct undetermined case
    from the "noisy N" one above: there is no walked floor to fall back to,
    so W must read `None` too (smoke #2, 2026-08-25: it used to silently
    stay 0, and 0 is a valid, wrong-looking W that then fed `cap_check =
    0 * 2**rank = 0`, tripping a spurious `cap_mismatch` on top of the
    already-correct `incomplete` verdict).

    Returns (W_or_None, per_n, noisy_w)."""
    per_n = {}
    for f in {r["family"] for r in sel(rows, hint, "wayscan")}:
        n = int(f[1:])
        d = warm_by_round(rows, hint, "wayscan", f, bad)
        es = {rnd: e_of(t, t_hit, t_thrash) for rnd, t in d.items()}
        vals = list(es.values())
        clean = [v for v in vals if not (isinstance(v, float) and math.isnan(v))]
        noisy = len(vals) >= 2 and len(clean) == len(vals) and (max(vals) - min(vals)) > ROUND_RANGE
        hit = bool(es) and not noisy and all((not math.isnan(e)) and e <= HIT_E for e in vals)
        per_n[n] = {"e_by_round": es, "hit": hit, "noisy": noisy}

    if not per_n:
        return None, per_n, False

    ns = sorted(per_n)
    W = 0
    break_n = None
    for n in ns:
        if per_n[n]["hit"] and n == W + 1:
            W = n
        else:
            break_n = n
            break

    noisy_w = False
    if break_n is not None and per_n[break_n]["noisy"]:
        if any(per_n[n]["hit"] for n in ns if n > break_n):
            noisy_w = True

    return (None if noisy_w else W), per_n, noisy_w


def cap_check(W, rank):
    return W * (2 ** rank)


# ---- E8: apply g to dcoh_set_assoc's family ----------------------------------------
def bucket_of(addr, groups):
    return tuple(bin(addr & sum(1 << b for b in g)).count("1") & 1 for g in groups)


def assoc_reconcile(groups, W, masks, base, kmax):
    """Returns {k: {"n_buckets": int, "max_per_bucket": int, "fits": bool}}
    for k = 0..kmax, applying the measured bucket-groups `g` to the k-bit
    XOR family built from `masks` over `base` (spec §6 E8)."""
    out = {}
    for k in range(kmax + 1):
        hist = {}
        for i in range(1 << k):
            a = base
            for j in range(k):
                if (i >> j) & 1:
                    a ^= masks[j]
            key = bucket_of(a, groups)
            hist[key] = hist.get(key, 0) + 1
        out[k] = {"n_buckets": len(hist), "max_per_bucket": max(hist.values()), "fits": max(hist.values()) <= W}
    return out


def assoc_judge(rec):
    """E8, JUDGED not just computed (2026-08-24 final review, item 8):
      - every k <= 2 must fit (max_per_bucket <= W);
      - k = 3 must NOT fit;
      - n_buckets must be non-decreasing in k.
    Returns True/False, or None when there is nothing to judge (empty
    reconcile)."""
    if not rec:
        return None
    ks = sorted(rec)
    if any(k <= 2 and not rec[k]["fits"] for k in ks):
        return False
    if 3 in rec and rec[3]["fits"]:
        return False
    buckets = [rec[k]["n_buckets"] for k in ks]
    if any(b2 < b1 for b1, b2 in zip(buckets, buckets[1:])):
        return False
    return True


# ---- the campaign ------------------------------------------------------------------
def analyze_rows(rows, hint, assoc_masks=None, assoc_base=None):
    """Pure: everything analyze() does, minus the disk read.  Kept separate so
    verdict logic (G-J incomplete, verdict precedence, NaN-safety) is testable
    on synthetic rows with no file I/O."""
    g = {"hint": hint}
    t_hit, t_cold = calib(rows, hint)
    g.update(t_hit=t_hit, t_cold=t_cold)
    g["gc_ok"] = gc_calib_ok(t_hit, t_cold)   # informational; the STOP itself is the runner's job

    bad = nc_invalid_cells(rows)              # G-D, spec §5.3 amended 2026-08-24
    invalid_cells = sorted([f, r] for (_, f, r) in bad)

    tstar = pick_tstar(rows, hint, t_hit, t_cold, bad)
    g["t_star"] = tstar

    bucket_bits = kernel_bits = ambiguous_bits = noisy_bits = []
    k_star = []
    t_thrash, e_ref_thrash, e_ref_hit, per_k, noisy_k = float("nan"), float("nan"), float("nan"), {}, []
    folded_pairs = ambiguous_pairs = noisy_pairs = []
    rank, groups = 0, []
    W, per_n, noisy_n = 0, {}, []
    noisy_w = False
    verdicts, t_b, t_k, ok_refs = {}, float("nan"), float("nan"), False
    pv = {}
    cond_unseparable = False
    cond_unseparable_bitscan = False
    cond_unseparable_ladder = False
    cond_tstar_ladder_disagrees = False

    if tstar is not None:
        # ladder() first -- bit_verdicts (2026-08-25 second amendment) needs
        # t_thrash for G-G's bitscan half, and ladder() has no dependency on
        # bit_verdicts' own output, so there is no ordering conflict.
        t_thrash, e_ref_thrash, e_ref_hit, per_k, noisy_k = ladder(rows, hint, t_hit, bad)

        # G-T third clause (spec §5.3, amended 2026-08-24 final review): the
        # ladder's own e(H_3) must ALSO read as a miss -- H_3 = F(T*), so if
        # the ladder's yardstick disagrees with triple's miss_raw verdict on
        # the very same family, T* did not really miss.
        if not math.isnan(e_ref_thrash) and e_ref_thrash < HIT_E:
            cond_tstar_ladder_disagrees = True
            cond_unseparable = True

        # G-G ladder half (spec §5.3 G-G): e_ref_thrash - e_ref_hit >= SEP_MIN.
        if per_k and not (math.isnan(e_ref_thrash) or math.isnan(e_ref_hit)) and (e_ref_thrash - e_ref_hit) < SEP_MIN:
            cond_unseparable_ladder = True
            cond_unseparable = True

        # G-I on ladder rungs (2026-08-25 amendment: rung 4 dropped, rung 2
        # added -- e_ref_hit is now H_2, not H_4): a noisy rung 2, 3 or 6
        # means t_thrash / e_ref_hit / e_ref_thrash are still computed, but a
        # reference the verdict leans on is not trustworthy -> unseparable.
        if any(k in (2, 3, LADDER_KMAX) for k in noisy_k):
            cond_unseparable = True

        # bitscan/pairscan classification against the two measured
        # references (spec 3.4, 2026-08-25 second amendment: no clustering).
        # G-G's bitscan half (ok_refs) is now judged INSIDE bit_verdicts,
        # since it needs t_thrash when available and a miss_raw-scale
        # fallback when it is not (a `--smoke` campaign, say) -- both branches
        # live next to each other there instead of split across two call
        # sites the way the clustering-era code had to.
        verdicts, t_b, t_k, ok_refs = bit_verdicts(rows, hint, tstar, t_hit, t_cold, t_thrash, bad)
        if not ok_refs:
            cond_unseparable_bitscan = True
            cond_unseparable = True
        bucket_bits = sorted(b for b, (_, v) in verdicts.items() if v == "bucket")
        kernel_bits = sorted(b for b, (_, v) in verdicts.items() if v == "kernel")
        ambiguous_bits = sorted(b for b, (_, v) in verdicts.items() if v == "ambiguous")
        noisy_bits = sorted(b for b, (_, v) in verdicts.items() if v == "noisy")
        k_star = (list(tstar) + sorted((b for b in kernel_bits if b > 15 and b not in tstar), reverse=True))[:KERNEL_NEEDED]

        if ok_refs:
            pv = pair_verdicts(rows, hint, t_b, t_k)
            folded_pairs = sorted([list(p) for p, (_, v) in pv.items() if v == "folded"])
            ambiguous_pairs = sorted([list(p) for p, (_, v) in pv.items() if v == "ambiguous"])
            noisy_pairs = sorted([list(p) for p, (_, v) in pv.items() if v == "noisy"])

        rank, groups = rank_of(bucket_bits, [tuple(p) for p in folded_pairs])
        W, per_n, noisy_w = wayscan_w(rows, hint, t_hit, t_thrash, bad)
        noisy_n = sorted(n for n, v in per_n.items() if v.get("noisy"))

    cond_no_kernel_triple = tstar is None
    cond_fallback = not gc_wayscan_ok(rows, hint, t_cold)
    cap = cap_check(W, rank) if W is not None else None
    # cap_mismatch gated on rank > 0 and W not None (item 12, round-3 review):
    # rank == 0 already means no bucket bits were found (covered by another
    # verdict upstream), and W == None means undetermined, not wrong.
    cond_cap_mismatch = (rank > 0) and (W is not None) and (cap != CAPACITY)
    # G-H over pairs (item 11, round-3 review): ambiguous bits AND ambiguous
    # pairs both count toward the "g is not linear" tally.
    cond_nonlinear = (len(ambiguous_bits) + len(ambiguous_pairs)) >= 2
    missing_phases = [p for p in PHASES if not _phase_present(rows, hint, p)]
    cond_incomplete = bool(missing_phases) or len(k_star) < KERNEL_NEEDED

    checks = {
        "no_kernel_triple": cond_no_kernel_triple,
        "incomplete": cond_incomplete,
        "fallback_needed": cond_fallback,
        "unseparable": cond_unseparable,
        "nonlinear": cond_nonlinear,
        "cap_mismatch": cond_cap_mismatch,
    }
    flags = [name for name in VERDICT_ORDER if checks[name]]
    verdict = flags[0] if flags else "consistent"
    # extra, non-verdict-vocabulary flags: these never participate in verdict
    # precedence, only in the `flags` list (appended after verdict selection).
    if cond_unseparable_bitscan:
        flags.append("unseparable_bitscan")
    if cond_unseparable_ladder:
        flags.append("unseparable_ladder")
    if cond_tstar_ladder_disagrees:
        flags.append("tstar_ladder_disagrees")
    if bad:
        flags.append("nc_unflat")
    if noisy_w:
        flags.append("noisy_w")

    g.update(
        verdict=verdict, flags=flags, missing_phases=missing_phases,
        invalid_cells=invalid_cells,
        bucket_bits=bucket_bits, kernel_bits=kernel_bits, ambiguous_bits=ambiguous_bits,
        noisy_bits=noisy_bits, k_star=k_star,
        t_thrash=t_thrash, e_ref_thrash=e_ref_thrash, e_ref_hit=e_ref_hit, ladder={str(k): v for k, v in per_k.items()},
        noisy_k=noisy_k,
        folded_pairs=folded_pairs, ambiguous_pairs=ambiguous_pairs, noisy_pairs=noisy_pairs,
        rank=rank, index_lines=groups, sets_times_slices=2 ** rank,
        W=W, wayscan={str(n): v for n, v in per_n.items()}, noisy_n=noisy_n,
        cap_check=cap,
    )
    if assoc_masks and W is not None:
        g["assoc_reconcile"] = assoc_reconcile(groups, W, assoc_masks, assoc_base, kmax=min(8, len(assoc_masks)))
        aj = assoc_judge(g["assoc_reconcile"])
        if aj is True:
            g["flags"].append("assoc_ok")
        elif aj is False:
            g["flags"].append("assoc_fail")
    # A cache for write_tables, so it can reuse these verdicts instead of
    # recomputing bit_verdicts/pair_verdicts without G-D's exclusion applied
    # (item 17, round-3 review).  Leading underscore: write_geometry_json
    # strips it before the JSON hits disk -- never part of the frozen schema.
    g["_cache"] = {"bit_verdicts": verdicts, "t_b": t_b, "t_k": t_k,
                   "ok_refs": ok_refs, "pair_verdicts": pv}
    return g, rows


def analyze(campaign_dir, hint, assoc_masks=None, assoc_base=None):
    rows = load_rows(campaign_dir)
    return analyze_rows(rows, hint, assoc_masks, assoc_base)


def _sanitize(obj):
    """JSON must not contain NaN/Infinity (spec §7): recursively replace them
    with None so a strict reader (allow_nan=False, or any conforming JSON
    parser) never chokes on this file."""
    if isinstance(obj, float):
        return None if (math.isnan(obj) or math.isinf(obj)) else obj
    if isinstance(obj, dict):
        return {k: _sanitize(v) for k, v in obj.items()}
    if isinstance(obj, (list, tuple)):
        return [_sanitize(v) for v in obj]
    return obj


def write_geometry_json(campaign_dir, hint, g):
    path = os.path.join(campaign_dir, "geometry.json")
    old = {}
    if os.path.isfile(path):
        with open(path) as fh:
            old = json.load(fh)
    # strip the write_tables cache (leading underscore): never part of the
    # frozen schema, see analyze_rows.
    old[hint] = {k: v for k, v in g.items() if not k.startswith("_")}
    with open(path, "w") as fh:
        json.dump(_sanitize(old), fh, indent=2, sort_keys=True, allow_nan=False)
    return path


def write_tables(campaign_dir, hint, rows, g):
    def w(name, header, lines):
        with open(os.path.join(campaign_dir, name), "w", newline="") as fh:
            cw = csv.writer(fh)
            cw.writerow(header)
            cw.writerows(lines)
    t_hit, t_cold, t_thr = g["t_hit"], g["t_cold"], g.get("t_thrash", float("nan"))

    lines = []
    for f in sorted({r["family"] for r in sel(rows, hint, "triple")}, key=lambda n: n):
        for rnd, t in warm_by_round(rows, hint, "triple", f).items():
            lines.append([hint, f, rnd, "%.2f" % t, "%.2f" % t_cold, int(miss_raw(t, t_hit, t_cold)), "%.3f" % e_of(t, t_hit, t_thr)])
    if g.get("t_star"):
        tname = "T%d.%d.%d" % tuple(g["t_star"])
        d = warm_by_round(rows, hint, "triple", tname)
        if d:
            t = median(d.values())
            lines.append([hint, "t_star=" + tname, "all", "%.2f" % t, "%.2f" % t_cold,
                          int(miss_raw(t, t_hit, t_cold)), "%.3f" % e_of(t, t_hit, t_thr)])
    w("triple.csv", ["hint", "bits", "round", "t_op_ns", "t_cold_ns", "miss_raw", "e"], lines)

    lines = []
    for k in range(LADDER_KMAX + 1):
        cd = cold_by_round(rows, hint, "ladder", "H%d" % k)
        for rnd, t in warm_by_round(rows, hint, "ladder", "H%d" % k).items():
            tc = cd.get(rnd)
            lines.append([hint, k, 2 ** k, rnd, "%.2f" % t,
                          "%.2f" % tc if tc is not None else "", "%.3f" % e_of(t, t_hit, t_thr)])
    w("ladder.csv", ["hint", "k", "nlines", "round", "t_op_ns", "t_cold_ns", "e"], lines)

    cache = g.get("_cache", {})
    if g.get("t_star"):
        verdicts = cache.get("bit_verdicts", {})
        t_b = cache.get("t_b", float("nan"))
        t_k = cache.get("t_k", float("nan"))
        ok_refs = cache.get("ok_refs", False)
        lines = []
        for b, (t, v) in sorted(verdicts.items()):
            for rnd, tr in warm_by_round(rows, hint, "bitscan", "b%d" % b).items():
                lines.append([hint, b, rnd, "%.3f" % e_of(tr, t_hit, t_thr), v])
            lines.append([hint, b, "all", "%.3f" % e_of(t, t_hit, t_thr), v])
        w("bitscan.csv", ["hint", "bit", "round", "e", "verdict"], lines)

        lines = []
        if ok_refs:
            pv = cache.get("pair_verdicts", {})
            for (a, b), (t, v) in sorted(pv.items()):
                d = warm_by_round(rows, hint, "pairscan", "b%d^b%d" % (a, b))
                for rnd, tr in d.items():
                    lines.append([hint, a, b, rnd, "%.3f" % e_of(tr, t_hit, t_thr), v])
                lines.append([hint, a, b, "all", "%.3f" % e_of(t, t_hit, t_thr), v])
        w("pairscan.csv", ["hint", "b1", "b2", "round", "e", "verdict"], lines)

    lines = []
    for n, v in sorted(g.get("wayscan", {}).items(), key=lambda kv: int(kv[0])):
        d = warm_by_round(rows, hint, "wayscan", "W%s" % n)
        for rnd, e in v["e_by_round"].items():
            t = d.get(rnd)
            lines.append([hint, n, rnd, "%.2f" % t if t is not None else "", "%.3f" % e, int(v["hit"])])
    w("wayscan.csv", ["hint", "N", "round", "t_op_ns", "e", "hit"], lines)


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("campaign_dir")
    ap.add_argument("--hint", default="shared")
    ap.add_argument("--emit", choices=["tstar", "kernel-bits", "bucket-bits", "gc"])
    ap.add_argument("--assoc-masks", help="file with one hex mask per line (dcoh_set_assoc family)")
    ap.add_argument("--assoc-base", type=lambda s: int(s, 0))
    a = ap.parse_args(argv)
    masks = None
    if a.assoc_masks:
        with open(a.assoc_masks) as fh:
            masks = [int(x, 0) for x in fh.read().split()]
    g, rows = analyze(a.campaign_dir, a.hint, masks, a.assoc_base)
    if a.emit == "tstar":
        print(",".join(map(str, g["t_star"])) if g.get("t_star") else "")
        return 0
    if a.emit == "kernel-bits":
        print(",".join(map(str, g.get("k_star", []))))
        return 0
    if a.emit == "bucket-bits":
        print(",".join(map(str, g.get("bucket_bits", []))))
        return 0
    if a.emit == "gc":
        print("ok" if gc_calib_ok(g["t_hit"], g["t_cold"]) else "fail")
        return 0
    write_tables(a.campaign_dir, a.hint, rows, g)
    write_geometry_json(a.campaign_dir, a.hint, g)
    print(json.dumps(_sanitize({k: g[k] for k in ("verdict", "t_star", "bucket_bits", "rank", "W", "cap_check") if k in g})))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
