"""test_analyze_geometry -- pin the verdict logic of spec 2026-08-24-dcoh-geometry-ds
§5.2 / §5.4 / §6 E8 on synthetic rows.  Rows are dicts shaped like result.csv
(spec §7); no file I/O here except the one geometry.json / NaN test, which
uses pytest's tmp_path fixture.

Round 1 fix (task review): §3.4 anchored two-medoid clustering, §5.3 G-I
(noisy cells) / G-J (incomplete campaigns), §5.4 verdict precedence, and
NaN-safety in e_of / geometry.json."""
import json
import math
import os
import sys

import pytest

# python/ is not a package (no __init__.py anywhere); every test under it puts
# its own directory on sys.path -- see device_bw_lat/test_adm_split.py.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_geometry as ag  # noqa: E402


def row(phase, hint, family, launch, times, ns_per_op, rnd=1, lap=0, nlines=None, gate="ok"):
    return {"round": str(rnd), "phase": phase, "hint": hint, "family": family, "launch": launch,
            "lap": str(lap), "times": str(times), "cycles": str(int(ns_per_op * times / ag.NS_PER_CYCLE)),
            "nlines": str(nlines if nlines is not None else times), "gate_flags": gate, "status": "success"}


def _calib0_rows():
    return ([row("calib0", "shared", "C0", "warm", 64, 120.0, rnd=r) for r in (1, 2, 3)] +
            [row("calib0", "shared", "C0", "cold", 1, 420.0, rnd=r) for r in (1, 2, 3)])


# ---------------------------------------------------------------------------
# t_op / calib / miss_raw (unchanged by the round-1 fixes)
# ---------------------------------------------------------------------------
def test_t_op_uses_400mhz():
    assert ag.t_op(row("calib0", "shared", "C0", "warm", 64, 120.0)) == pytest.approx(120.0)


def test_calib_and_miss_raw():
    rows = _calib0_rows()
    t_hit, t_cold = ag.calib(rows, "shared")
    assert (t_hit, t_cold) == (120.0, 420.0)
    assert not ag.miss_raw(125.0, t_hit, t_cold)        # 5 ns above hit: within 5 % of 300
    assert ag.miss_raw(140.0, t_hit, t_cold)            # 20 ns above: a miss


# ---------------------------------------------------------------------------
# Fix 6: pick_tstar is literal spec §5.4 -- each candidate triple is checked
# in isolation ("miss_raw holds in EVERY round"), not by cross-round
# agreement on a "first missing" index.
# ---------------------------------------------------------------------------
def _triple_rows(t29=(122.0, 122.0, 122.0), t28=(300.0, 300.0, 300.0), t27=(310.0, 310.0, 310.0)):
    rows = []
    for i, r in enumerate((1, 2, 3)):
        rows += _calib0_rows_for(r)
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, t29[i], rnd=r, nlines=8))
        rows.append(row("triple", "shared", "T28.27.26", "warm", 512, t28[i], rnd=r, nlines=8))
        rows.append(row("triple", "shared", "T27.26.25", "warm", 512, t27[i], rnd=r, nlines=8))
    return rows


def _calib0_rows_for(rnd):
    return [row("calib0", "shared", "C0", "warm", 64, 120.0, rnd=rnd),
            row("calib0", "shared", "C0", "cold", 1, 420.0, rnd=rnd)]


def test_pick_tstar_requires_miss_in_every_round_not_just_agreement():
    # T29.28.27 misses in round 2 ONLY -- does not qualify even though a
    # "first missing per round" scheme might have picked it via agreement.
    rows = _triple_rows(t29=(122.0, 300.0, 122.0))
    assert ag.pick_tstar(rows, "shared", 120.0, 420.0) == [28, 27, 26]


def test_pick_tstar_falls_through_to_next_triple():
    # T28.27.26 misses in only two of three rounds (round 3 hits) -> does not
    # qualify; T27.26.25 misses in all three -> T*.
    rows = _triple_rows(t28=(300.0, 300.0, 122.0))
    assert ag.pick_tstar(rows, "shared", 120.0, 420.0) == [27, 26, 25]


def test_pick_tstar_none_when_nothing_misses_every_round():
    rows = _triple_rows(t28=(300.0, 300.0, 122.0), t27=(310.0, 310.0, 122.0))
    assert ag.pick_tstar(rows, "shared", 120.0, 420.0) is None


# ---------------------------------------------------------------------------
# bit_verdicts classifies against two fixed, measured references -- never a
# moving cluster centre (spec 3.4, amended 2026-08-25 a second time).
# ---------------------------------------------------------------------------
def test_bit_verdicts_outliers_are_ambiguous_never_bucket():
    # 3 bucket bits at ~120 (t_hit = t_b), 15 kernel bits at 850-856 (F(T*) =
    # t_k = 850, with the anchor among them -- a kernel bit's F_b is the same
    # 8-lines-in-one-bucket shape as F(T*)), 3 outliers at 400-410, between
    # the two references.  Classifying against two FIXED, measured references
    # (spec 3.4, amended 2026-08-25 a second time to drop clustering) has no
    # failure mode here: a reference cannot be dragged off its true value by
    # an outlier the way a cluster centroid could (round 1 needed a 10-bucket-
    # bit workaround for exactly this reason -- see redesign-fix-report.md --
    # the fix below is the literal 3-bucket-bit scenario from the plan).
    rows = []
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        for b, t in ((6, 118.0), (7, 120.0), (8, 122.0)):
            rows.append(row("bitscan", "shared", "b%d" % b, "warm", 512, t, rnd=r, nlines=8))
        for i, b in enumerate(range(40, 55)):
            rows.append(row("bitscan", "shared", "b%d" % b, "warm", 512, 850.0 + i * 0.4, rnd=r, nlines=8))
        for b, t in ((60, 400.0), (61, 405.0), (62, 410.0)):
            rows.append(row("bitscan", "shared", "b%d" % b, "warm", 512, t, rnd=r, nlines=8))
    v, t_b, t_k, ok_refs = ag.bit_verdicts(rows, "shared", [29, 28, 27],
                                            t_hit=120.0, t_cold=420.0, t_thrash=float("nan"))
    assert ok_refs
    assert all(v[b][1] == "bucket" for b in (6, 7, 8))
    assert all(v[b][1] == "kernel" for b in range(40, 55))
    assert all(v[b][1] == "ambiguous" for b in (60, 61, 62))


# ---------------------------------------------------------------------------
# bit_verdicts / pair_verdicts: merged interface (verdicts, t_b, t_k, ok_refs)
# 2026-08-25 (second amendment): F(T*) IS t_k, the kernel-level reference (an
# 8-line-in-one-bucket family), t_hit IS t_b, the bucket-level reference (a
# bucket bit splits F_b into two 4-line buckets that both hit) -- no
# clustering, every F_b is judged against these two fixed, measured points.
# ---------------------------------------------------------------------------
def test_bit_verdicts_kernel_near_tk_bucket_near_tb():
    rows = []
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        for b in range(6, 16):                                       # 10 bucket bits: hit level (4+4 split)
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 120.0 + b * 0.1, rnd=r, nlines=8))
        for b in range(16, 27):                                      # 11 kernel bits: stay in one bucket, F(T*)'s level
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 850.0 + b * 0.1, rnd=r, nlines=8))
    v, t_b, t_k, ok_refs = ag.bit_verdicts(rows, "shared", [29, 28, 27],
                                            t_hit=120.0, t_cold=420.0, t_thrash=float("nan"))
    assert ok_refs
    assert all(v[b][1] == "bucket" for b in range(6, 16))
    assert all(v[b][1] == "kernel" for b in range(16, 27))
    assert 29 not in v and 27 not in v


# ---------------------------------------------------------------------------
# G-G: t_k and t_b too close -> unseparable, no bucket/kernel verdicts at
# all (2026-08-25 second amendment: the gate that used to require F(T*)
# landing in the clean kernel CLUSTER is now this direct reference-gap test).
# ---------------------------------------------------------------------------
def test_bit_verdicts_unseparable_when_references_too_close():
    # t_k (F(T*)'s own level, 850) and t_b (t_hit, 845) sit only 5 ns apart --
    # G-G's bar is 15% of (t_thrash - t_hit) = 15% of 55 = 8.25 ns; nowhere
    # close.  No bucket/kernel verdicts; every measured bit reads `ambiguous`.
    rows = []
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b6", "warm", 512, 846.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b20", "warm", 512, 849.0, rnd=r, nlines=8))
    v, t_b, t_k, ok_refs = ag.bit_verdicts(rows, "shared", [29, 28, 27],
                                            t_hit=845.0, t_cold=1700.0, t_thrash=900.0)
    assert not ok_refs
    assert v and all(vv == "ambiguous" for _, vv in v.values())


# ---------------------------------------------------------------------------
# Regression: t_k < t_b (a broken run where F(T*) reads FASTER than
# calib0).  G-G's inequality must not silently flip sign and call this
# separated -- both the after-ladder ratio and the before-ladder miss_raw-
# scale fallback must read it as unseparable.
# ---------------------------------------------------------------------------
def test_bit_verdicts_unseparable_when_tk_below_tb_with_thrash():
    rows = []
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 100.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b6", "warm", 512, 105.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b20", "warm", 512, 850.0, rnd=r, nlines=8))
    v, t_b, t_k, ok_refs = ag.bit_verdicts(rows, "shared", [29, 28, 27],
                                            t_hit=120.0, t_cold=420.0, t_thrash=900.0)
    assert t_k < t_b
    assert not ok_refs
    assert v and all(vv == "ambiguous" for _, vv in v.values())


def test_bit_verdicts_unseparable_when_tk_below_tb_without_thrash():
    rows = []
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 100.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b6", "warm", 512, 105.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b20", "warm", 512, 850.0, rnd=r, nlines=8))
    v, t_b, t_k, ok_refs = ag.bit_verdicts(rows, "shared", [29, 28, 27],
                                            t_hit=120.0, t_cold=420.0, t_thrash=float("nan"))
    assert t_k < t_b
    assert not ok_refs
    assert v and all(vv == "ambiguous" for _, vv in v.values())


def test_gg_bitscan_half_unseparable_when_tk_below_tb_end_to_end():
    # A doubly-broken run: t_cold < t_hit, so miss_raw's own threshold goes
    # NEGATIVE and pick_tstar can still find a T* whose own reading sits
    # below t_hit.  This construction is necessary to reach t_k < t_b through
    # the FULL pipeline: pick_tstar and bit_verdicts share the same t_hit /
    # t_cold, and every round that qualifies T* already individually
    # satisfies t_warm - t_hit >= MISS_RAW_FRAC * (t_cold - t_hit); with a
    # normal (positive) threshold that forces t_k > t_hit too, so t_k < t_b
    # is unreachable once T* is found unless t_cold itself is broken.
    rows = []
    for r in (1, 2, 3):
        rows.append(row("calib0", "shared", "C0", "warm", 64, 850.0, rnd=r))
        rows.append(row("calib0", "shared", "C0", "cold", 1, 120.0, rnd=r))
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 820.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b6", "warm", 512, 830.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b20", "warm", 512, 840.0, rnd=r, nlines=8))
    g, _ = ag.analyze_rows(rows, "shared")
    assert g["t_star"] == [29, 28, 27]
    assert "unseparable_bitscan" in g["flags"]
    assert "unseparable" in g["flags"]
    assert g["bucket_bits"] == []
    assert g["kernel_bits"] == []
    assert 6 in g["ambiguous_bits"] and 20 in g["ambiguous_bits"]


# ---------------------------------------------------------------------------
# Fix 7: G-I noisy cells (bits, pairs, wayscan N), excluded from
# bucket_bits / kernel_bits / the folded graph / hit().
# ---------------------------------------------------------------------------
def test_bit_verdicts_flags_noisy_bit():
    rows = []
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        for b in range(6, 15):                       # clean bucket bits
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 120.0 + b * 0.1, rnd=r, nlines=8))
        for b in range(16, 27):                       # clean kernel bits
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 850.0 + b * 0.1, rnd=r, nlines=8))
    noisy_t = {1: 120.0, 2: 130.0, 3: 800.0}
    for r in (1, 2, 3):
        rows.append(row("bitscan", "shared", "b15", "warm", 512, noisy_t[r], rnd=r, nlines=8))
    v, t_b, t_k, ok_refs = ag.bit_verdicts(rows, "shared", [29, 28, 27],
                                            t_hit=120.0, t_cold=420.0, t_thrash=float("nan"))
    assert ok_refs
    assert v[15][1] == "noisy"
    assert 15 not in [b for b, (_, vv) in v.items() if vv in ("bucket", "kernel")]


def test_pair_verdicts_flags_noisy_pair():
    tstar = [29, 28, 27]
    rows = []
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        for b in range(6, 15):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 120.0 + b * 0.1, rnd=r, nlines=8))
        for b in range(16, 27):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 850.0 + b * 0.1, rnd=r, nlines=8))
    pair_t = {1: 120.0, 2: 125.0, 3: 800.0}
    for r in (1, 2, 3):
        rows.append(row("pairscan", "shared", "b6^b7", "warm", 512, pair_t[r], rnd=r, nlines=8))
    verdicts, t_b, t_k, ok_refs = ag.bit_verdicts(rows, "shared", tstar,
                                                   t_hit=120.0, t_cold=420.0, t_thrash=float("nan"))
    assert ok_refs
    pv = ag.pair_verdicts(rows, "shared", t_b, t_k)
    assert pv[(6, 7)][1] == "noisy"


def test_wayscan_w_flags_noisy_n():
    rows = []
    for r in (1, 2, 3):
        for n in (1, 2, 3, 4):
            for lap in range(1, 8):
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, 120.0, rnd=r, lap=lap, nlines=n))
    noisy_t = {1: 120.0, 2: 120.0, 3: 700.0}
    for r in (1, 2, 3):
        for lap in range(1, 8):
            rows.append(row("wayscan", "shared", "W5", "lap", 5, noisy_t[r], rnd=r, lap=lap, nlines=5))
    W, per_n, noisy_w = ag.wayscan_w(rows, "shared", 120.0, 800.0)
    assert per_n[5]["noisy"] is True
    assert per_n[5]["hit"] is False
    # N=5 is noisy but nothing beyond it was ever tested -- no evidence the
    # chain would have continued, so the floor W=4 stands (round-3 review,
    # item 4: only a noisy N with a later hit past it makes W undetermined).
    assert W == 4
    assert noisy_w is False


# ---------------------------------------------------------------------------
# ladder / e_of (fix 2: NaN-safe; round-2: G-I on ladder rungs -> noisy_k)
# ---------------------------------------------------------------------------
def test_ladder_and_e():
    rows = []
    for r in (1, 2, 3):
        for k, t in enumerate((120, 120, 120, 300, 480, 700, 800)):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, float(t), rnd=r, nlines=2 ** k))
    t_thrash, e_ref_thrash, e_ref_hit, per_k, noisy_k = ag.ladder(rows, "shared", 120.0)
    assert t_thrash == 800.0
    # e_ref_thrash = e(H_3), e_ref_hit = e(H_2) (2026-08-25 amendment: H_4 is
    # no longer a reference point).
    assert e_ref_thrash == pytest.approx((300 - 120) / (800 - 120))
    assert e_ref_hit == pytest.approx((120 - 120) / (800 - 120))
    assert ag.e_of(50.0, 120.0, 800.0) == 0.0 and ag.e_of(900.0, 120.0, 800.0) == 1.0
    assert noisy_k == []          # every rung reads identically across all 3 rounds


def test_e_of_nan_safe():
    assert math.isnan(ag.e_of(150.0, 120.0, float("nan")))
    assert math.isnan(ag.e_of(float("nan"), 120.0, 800.0))
    assert math.isnan(ag.e_of(150.0, 120.0, 120.0))          # t_thrash == t_hit, not > it


# ---------------------------------------------------------------------------
# rank / wayscan_w / cap_check / assoc_reconcile -- unchanged by round-1 fixes
# ---------------------------------------------------------------------------
def test_rank_union_find_with_a_three_bit_xor_line():
    # bits 6..15 are bucket bits; 13, 14, 15 feed ONE index line -> all three pairs folded -> rank 8
    folded = [(13, 14), (13, 15), (14, 15)]
    rank, groups = ag.rank_of(list(range(6, 16)), folded)
    assert rank == 8
    assert {13, 14, 15} in [set(g) for g in groups]


def test_wayscan_w_requires_all_smaller_n_to_hit():
    rows = []
    for r in (1, 2, 3):
        for n in range(1, 17):
            t = 120.0 if n <= 4 else 120.0 + 60.0 * (n - 4)
            for lap in range(1, 8):
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, t, rnd=r, lap=lap, nlines=n))
    W, per_n, noisy_w = ag.wayscan_w(rows, "shared", 120.0, 800.0)
    assert W == 4
    assert noisy_w is False
    assert ag.cap_check(4, 10) == 4096


def test_assoc_reconcile_e1_geometry():
    # E1: index = PA[14:6] (9 lines), slice = PA[15]; W = 4.  An "assoc-like" family
    # that pins PA[16:6] and flips bits 17..24: every line lands in ONE bucket,
    # so 4 lines fit and 8 do not.
    groups = [[b] for b in range(6, 16)]
    masks = [1 << b for b in range(17, 25)]
    out = ag.assoc_reconcile(groups, 4, masks, 0x21c0000000, kmax=4)
    assert out[2]["max_per_bucket"] == 4 and out[3]["max_per_bucket"] == 8
    assert out[3]["n_buckets"] == 1
    # if PA[17] were a bucket bit instead, k = 3 would spread over 2 buckets x 4
    groups2 = [[b] for b in range(6, 15)] + [[17]]
    out2 = ag.assoc_reconcile(groups2, 4, masks, 0x21c0000000, kmax=3)
    assert out2[3]["n_buckets"] == 2 and out2[3]["max_per_bucket"] == 4


# ---------------------------------------------------------------------------
# Fix 1: G-J incomplete verdict + flags list + verdict precedence.
# ---------------------------------------------------------------------------
def test_incomplete_verdict_when_phases_missing():
    # only calib0 + triple: T* is findable, but bitscan/ladder/pairscan/wayscan
    # never ran.
    rows = _calib0_rows() + [row("triple", "shared", "T29.28.27", "warm", 512, 300.0, rnd=r, nlines=8)
                              for r in (1, 2, 3)]
    g, _ = ag.analyze_rows(rows, "shared")
    assert g["t_star"] == [29, 28, 27]
    assert g["verdict"] == "incomplete"
    assert "incomplete" in g["flags"]


def test_w_is_none_without_wayscan_data():
    # smoke #2 (2026-08-25), log/dcoh_geometry/smoke_20260825_155019: calib0
    # + triple + bitscan only (same scope as --smoke).  rank > 0 -- real
    # bucket bits exist -- but there is no walked floor at all, so W must
    # read None, not the old silent 0: 0 fed cap_check = 0 * 2**rank = 0,
    # tripping a spurious `cap_mismatch` alongside the already-correct
    # `incomplete` verdict.
    rows = _calib0_rows()
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b6", "warm", 512, 121.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b7", "warm", 512, 849.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b8", "warm", 512, 122.0, rnd=r, nlines=8))
    g, _ = ag.analyze_rows(rows, "shared")
    assert g["rank"] > 0
    assert g["W"] is None
    assert g["cap_check"] is None
    assert "cap_mismatch" not in g["flags"]
    assert g["verdict"] == "incomplete"


def test_verdict_priority_no_kernel_triple_beats_incomplete():
    # calib0 only: no triple rows at all -> both no_kernel_triple AND
    # incomplete hold; no_kernel_triple must win (spec §5.4 precedence).
    rows = _calib0_rows()
    g, _ = ag.analyze_rows(rows, "shared")
    assert g["verdict"] == "no_kernel_triple"
    assert "no_kernel_triple" in g["flags"]
    assert "incomplete" in g["flags"]
    assert g["flags"].index("no_kernel_triple") < g["flags"].index("incomplete")


# ---------------------------------------------------------------------------
# Fix 3: no NaN ever reaches geometry.json.
# ---------------------------------------------------------------------------
def test_geometry_json_has_no_nan(tmp_path):
    rows = _calib0_rows()
    g, _ = ag.analyze_rows(rows, "shared")
    assert math.isnan(g["t_thrash"])
    path = ag.write_geometry_json(str(tmp_path), "shared", g)
    with open(path) as fh:
        text = fh.read()

    def _reject(c):
        raise ValueError("unexpected JSON constant: %r" % (c,))

    data = json.loads(text, parse_constant=_reject)   # must not raise
    assert data["shared"]["t_thrash"] is None
    assert data["shared"]["verdict"] == "no_kernel_triple"


# ---------------------------------------------------------------------------
# Round 2, fix 1: G-I on ladder rungs -> noisy_k, and rung 2/3/6 noisy
# flags `unseparable` even though t_thrash/e_ref_thrash/e_ref_hit are still
# computed.  (2026-08-25 amendment: e_ref_hit is now e(H_2), not e(H_4), so
# the reference rungs G-I watches shifted from {3, 4, 6} to {2, 3, 6}.)
# ---------------------------------------------------------------------------
def test_ladder_noisy_rung_flags_unseparable():
    rows = _calib0_rows()
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
    for k, t in ((0, 120.0), (1, 120.0), (3, 300.0), (4, 480.0), (5, 700.0), (6, 800.0)):
        for r in (1, 2, 3):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, t, rnd=r, nlines=2 ** k))
    noisy_t = {1: 120.0, 2: 130.0, 3: 400.0}          # rung 2: e spread ~= 0.41 >> 0.15
    for r in (1, 2, 3):
        rows.append(row("ladder", "shared", "H2", "warm", 64 * 2 ** 2, noisy_t[r], rnd=r, nlines=2 ** 2))
    g, _ = ag.analyze_rows(rows, "shared")
    assert 2 in g["noisy_k"]
    assert "unseparable" in g["flags"]
    # t_thrash / e_ref_thrash / e_ref_hit are still computed despite the noisy rung
    assert g["t_thrash"] == 800.0
    assert not math.isnan(g["e_ref_hit"])


# ---------------------------------------------------------------------------
# Round 2, fix 2: G-G's bitscan half -- the cluster separation itself,
# converted to e units, must also clear SEP_MIN once t_thrash is known.
# ---------------------------------------------------------------------------
def _campaign_with_bitscan_sep(sep):
    """calib0 + triple + bitscan (bucket cluster ~120 = t_hit fixed, kernel
    cluster -- WITH the T* anchor -- at ~120+sep) + a healthy ladder
    (e_ref_thrash - e_ref_hit well above SEP_MIN, so only the bitscan-half
    G-G check can flag anything in these tests)."""
    rows = []
    for r in (1, 2, 3):
        rows += _calib0_rows_for(r)
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 120.0 + sep, rnd=r, nlines=8))
        for b in range(6, 16):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 120.0 + b * 0.05, rnd=r, nlines=8))
        for b in range(16, 27):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 120.0 + sep + b * 0.05, rnd=r, nlines=8))
        for k, t in enumerate((120, 120, 120, 300, 480, 700, 800)):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, float(t), rnd=r, nlines=2 ** k))
    return rows


def test_gg_bitscan_half_flags_unseparable_when_clusters_too_close():
    rows = _campaign_with_bitscan_sep(20.0)     # sep_e ~= 20.5 / 680 ~= 0.03 << 0.15
    g, _ = ag.analyze_rows(rows, "shared")
    assert "unseparable_bitscan" in g["flags"]
    assert "unseparable" in g["flags"]
    assert "unseparable_ladder" not in g["flags"]     # the ladder half is fine on its own


def test_gg_bitscan_half_ok_when_clusters_well_separated():
    rows = _campaign_with_bitscan_sep(300.0)    # sep_e ~= 300.5 / 680 ~= 0.44 >> 0.15
    g, _ = ag.analyze_rows(rows, "shared")
    assert "unseparable_bitscan" not in g["flags"]


# ---------------------------------------------------------------------------
# Final-review fix wave (2026-08-24), item 1: G-D, the nc control.
# ---------------------------------------------------------------------------
def _bitscan_campaign_with_nc(b6_nc):
    """calib0 (shared only) + triple + a 21-bit bitscan (10 bucket at ~120,
    11 kernel at ~850 -- with the T* anchor), with an nc twin for triple and
    every bitscan family.  b6's nc twin reads `b6_nc` every round; every
    other nc twin reads the flat 420.0 that becomes the run-wide nc
    median."""
    rows = _calib0_rows()
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        rows.append(row("triple", "nc", "T29.28.27", "warm", 512, 420.0, rnd=r, nlines=8))
        for b in range(6, 16):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 120.0 + b * 0.1, rnd=r, nlines=8))
            nc_t = b6_nc if b == 6 else 420.0
            rows.append(row("bitscan", "nc", f"b{b}", "warm", 512, nc_t, rnd=r, nlines=8))
        for b in range(16, 27):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 850.0 + b * 0.1, rnd=r, nlines=8))
            rows.append(row("bitscan", "nc", f"b{b}", "warm", 512, 420.0, rnd=r, nlines=8))
    return rows


def test_gd_nc_twin_outside_band_excludes_the_family_and_flags_nc_unflat():
    rows = _bitscan_campaign_with_nc(462.0)     # 420 * 1.10 -- 10% above the median, every round
    g, _ = ag.analyze_rows(rows, "shared")
    assert 6 not in g["bucket_bits"]
    assert 6 not in g["kernel_bits"]
    assert 6 not in g["ambiguous_bits"]
    assert 6 not in g["noisy_bits"]
    assert sum(1 for c in g["invalid_cells"] if c[0] == "b6") == 3
    assert "nc_unflat" in g["flags"]


def test_gd_nc_twin_within_band_changes_nothing():
    rows = _bitscan_campaign_with_nc(435.0)     # 420 * 1.0357 -- inside +-5%
    g, _ = ag.analyze_rows(rows, "shared")
    assert 6 in g["bucket_bits"]
    assert not g["invalid_cells"]
    assert "nc_unflat" not in g["flags"]


# ---------------------------------------------------------------------------
# Final-review fix wave, item 2: G-C calib0 half / gc_calib_ok / --emit gc.
# ---------------------------------------------------------------------------
def test_gc_calib_ok():
    assert ag.gc_calib_ok(120.0, 420.0) is True         # 120 < 210
    assert ag.gc_calib_ok(300.0, 420.0) is False         # 300 >= 210
    assert ag.gc_calib_ok(float("nan"), 420.0) is False  # calib0 absent -> fail, never ok
    assert ag.gc_calib_ok(120.0, float("nan")) is False


def test_analyze_rows_records_gc_ok():
    rows = _calib0_rows()
    g, _ = ag.analyze_rows(rows, "shared")
    assert g["gc_ok"] is True


# ---------------------------------------------------------------------------
# Final-review fix wave, item 3: G-C wayscan half judged on raw t_op, never
# through t_thrash -- a missing t_thrash must not manufacture a false
# fallback_needed.
# ---------------------------------------------------------------------------
def test_gc_wayscan_half_ignores_missing_t_thrash():
    # ladder present but every H6 row gate-flagged (bad=B) -> t_thrash is NaN.
    # N = 1, 2, 4 warm at ~120 vs t_cold 420 must still read as a clean hit
    # on RAW t_op, so fallback_needed must NOT fire.
    rows = _calib0_rows()
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 300.0, rnd=r, nlines=8))
        for k in range(6):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, 120.0 if k < 3 else 300.0,
                             rnd=r, nlines=2 ** k))
        rows.append(row("ladder", "shared", "H6", "warm", 64 * 64, 800.0, rnd=r, nlines=64, gate="B"))
        for n in (1, 2, 4):
            for lap in range(1, 8):
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, 120.0, rnd=r, lap=lap, nlines=n))
    g, _ = ag.analyze_rows(rows, "shared")
    assert math.isnan(g["t_thrash"])
    assert "fallback_needed" not in g["flags"]


def test_gc_wayscan_ok_false_when_a_present_n_reads_at_the_round_trip_floor():
    rows = _calib0_rows()
    for r in (1, 2, 3):
        for n in (1, 2):
            for lap in range(1, 8):
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, 120.0, rnd=r, lap=lap, nlines=n))
        for lap in range(1, 8):     # N=4 never comes back below t_cold/2 -- the control fails
            rows.append(row("wayscan", "shared", "W4", "lap", 4, 415.0, rnd=r, lap=lap, nlines=4))
    assert ag.gc_wayscan_ok(rows, "shared", 420.0) is False


def test_gc_wayscan_ok_undecidable_when_nothing_present():
    assert ag.gc_wayscan_ok([], "shared", 420.0) is True


# ---------------------------------------------------------------------------
# Final-review fix wave, item 4: W with a noisy N inside the chain.
# ---------------------------------------------------------------------------
def test_wayscan_w_undetermined_when_a_noisy_n_precedes_a_later_hit():
    rows = []
    hit_t = {1: 120.0, 2: 120.0, 3: 120.0, 4: 120.0}
    noisy_t = {1: 120.0, 2: 130.0, 3: 700.0}   # N=3: wild round-to-round spread
    miss_t = {1: 700.0, 2: 700.0, 3: 700.0}    # N=5+: a clean, non-noisy miss
    for r in (1, 2, 3):
        for n in (1, 2, 4):
            for lap in range(1, 8):
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, hit_t[n if n in hit_t else 1],
                                 rnd=r, lap=lap, nlines=n))
        for lap in range(1, 8):
            rows.append(row("wayscan", "shared", "W3", "lap", 3, noisy_t[r], rnd=r, lap=lap, nlines=3))
        for n in range(5, 9):
            for lap in range(1, 8):
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, miss_t[r], rnd=r, lap=lap, nlines=n))
    W, per_n, noisy_w = ag.wayscan_w(rows, "shared", 120.0, 800.0)
    assert per_n[3]["noisy"] is True
    assert W is None
    assert noisy_w is True


def test_analyze_rows_noisy_w_flag_and_no_cap_mismatch():
    # Same shape as above, wired through analyze_rows: W must come back None
    # (JSON null), flags must carry noisy_w, and cap_mismatch must NOT fire
    # even though a rank > 0 exists.
    rows = _calib0_rows()
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        for b in range(6, 16):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 120.0 + b * 0.1, rnd=r, nlines=8))
        for b in range(16, 27):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 850.0 + b * 0.1, rnd=r, nlines=8))
        for k, t in enumerate((120, 120, 120, 300, 480, 700, 800)):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, float(t), rnd=r, nlines=2 ** k))
        for n in (1, 2, 4):
            for lap in range(1, 8):
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, 120.0, rnd=r, lap=lap, nlines=n))
        noisy_t = {1: 120.0, 2: 130.0, 3: 700.0}
        for lap in range(1, 8):
            rows.append(row("wayscan", "shared", "W3", "lap", 3, noisy_t[r], rnd=r, lap=lap, nlines=3))
        for n in range(5, 9):
            for lap in range(1, 8):
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, 700.0, rnd=r, lap=lap, nlines=n))
    g, _ = ag.analyze_rows(rows, "shared")
    assert g["W"] is None
    assert g["cap_check"] is None
    assert "noisy_w" in g["flags"]
    assert "cap_mismatch" not in g["flags"]
    assert g["rank"] > 0


# ---------------------------------------------------------------------------
# Final-review fix wave, item 8: E8 judged, not just computed.
# ---------------------------------------------------------------------------
def test_assoc_judge_e1_geometry_ok_and_mismatch_fail():
    groups = [[b] for b in range(6, 16)]
    masks = [1 << b for b in range(17, 25)]
    out = ag.assoc_reconcile(groups, 4, masks, 0x21c0000000, kmax=4)
    assert ag.assoc_judge(out) is True     # every k<=2 fits, k=3 does not, n_buckets flat

    groups2 = [[b] for b in range(6, 15)] + [[17]]
    out2 = ag.assoc_reconcile(groups2, 4, masks, 0x21c0000000, kmax=3)
    assert ag.assoc_judge(out2) is False   # k=3 also fits here -- disagrees with E1

    assert ag.assoc_judge({}) is None


def test_analyze_rows_records_assoc_ok_flag():
    rows = _calib0_rows()
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        for b in range(6, 16):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 120.0 + b * 0.1, rnd=r, nlines=8))
        for b in range(16, 27):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 850.0 + b * 0.1, rnd=r, nlines=8))
        for k, t in enumerate((120, 120, 120, 300, 480, 700, 800)):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, float(t), rnd=r, nlines=2 ** k))
        for n in range(1, 5):
            for lap in range(1, 8):
                t = 120.0 if n <= 4 else 700.0
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, t, rnd=r, lap=lap, nlines=n))
    masks = [1 << b for b in range(17, 25)]
    with_assoc = ag.analyze_rows(rows, "shared", assoc_masks=masks, assoc_base=0x21c0000000)[0]
    assert "assoc_ok" in with_assoc["flags"]
    assert "assoc_fail" not in with_assoc["flags"]


# ---------------------------------------------------------------------------
# Final-review fix wave, item 11: G-T third clause (tstar_ladder_disagrees)
# and G-H over pairs (ambiguous_bits + ambiguous_pairs >= 2).
# ---------------------------------------------------------------------------
def test_gt_third_clause_flags_tstar_ladder_disagrees():
    # H_3 = F(T*) reads at 130 -- e(H3) = (130-120)/(800-120) = 0.0147 < 0.05:
    # the ladder itself says T* barely misses at all.
    rows = _calib0_rows()
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 300.0, rnd=r, nlines=8))
        for k, t in enumerate((120, 120, 120, 130, 480, 700, 800)):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, float(t), rnd=r, nlines=2 ** k))
    g, _ = ag.analyze_rows(rows, "shared")
    assert "tstar_ladder_disagrees" in g["flags"]
    assert "unseparable" in g["flags"]


def test_gh_nonlinear_counts_ambiguous_bits_and_pairs_together():
    # One ambiguous bit (b9, mid-gap) + one ambiguous pair (b6^b7, mid-gap)
    # must together clear the >= 2 threshold, even though neither alone does.
    # Bucket cluster ~120, kernel cluster (with T*) ~850, midpoint ~485.
    rows = _calib0_rows()
    for r in (1, 2, 3):
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        for b, t in ((6, 120.0), (7, 125.0), (8, 118.0)):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, t, rnd=r, nlines=8))
        for b, t in ((20, 850.0), (21, 860.0), (22, 840.0)):
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, t, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b9", "warm", 512, 485.0, rnd=r, nlines=8))   # mid-gap -> ambiguous
        rows.append(row("pairscan", "shared", "b6^b7", "warm", 512, 485.0, rnd=r, nlines=8))  # also mid-gap
    g, _ = ag.analyze_rows(rows, "shared")
    assert 9 in g["ambiguous_bits"]
    assert [6, 7] in g["ambiguous_pairs"]
    assert "nonlinear" in g["flags"]


# ---------------------------------------------------------------------------
# Final-review fix wave, item 12: cap_mismatch gated on rank > 0 and W not None.
# ---------------------------------------------------------------------------
def _campaign_with_close_references():
    """t_k (T*'s own level, 850) and t_b (t_hit, 845) sit only 5 ns apart --
    nowhere near G-G's 15%-of-(t_thrash - t_hit) bar (55 ns here).  calib0 +
    triple + a couple of bitscan bits + a healthy ladder, so ONLY the
    bitscan-half G-G check can flag anything (2026-08-25 second amendment:
    same shape as _campaign_with_bitscan_sep, but exercising the
    references-too-close end instead of a parametrised gap)."""
    rows = []
    for r in (1, 2, 3):
        rows.append(row("calib0", "shared", "C0", "warm", 64, 845.0, rnd=r))
        rows.append(row("calib0", "shared", "C0", "cold", 1, 900.0, rnd=r))
        rows.append(row("triple", "shared", "T29.28.27", "warm", 512, 850.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b6", "warm", 512, 846.0, rnd=r, nlines=8))
        rows.append(row("bitscan", "shared", "b20", "warm", 512, 849.0, rnd=r, nlines=8))
        for k, t in ((0, 845.0), (1, 845.0), (2, 845.0), (3, 900.0), (4, 900.0), (5, 900.0), (6, 900.0)):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, t, rnd=r, nlines=2 ** k))
    return rows


def test_gg_bitscan_half_unseparable_when_references_nearly_equal():
    rows = _campaign_with_close_references()
    g, _ = ag.analyze_rows(rows, "shared")
    assert g["t_star"] == [29, 28, 27]
    assert "unseparable_bitscan" in g["flags"]
    assert "unseparable" in g["flags"]
    assert g["bucket_bits"] == []
    assert g["kernel_bits"] == []


def test_cap_mismatch_not_raised_when_rank_is_zero():
    # Reuses the close-references fixture: ok_refs False -> bucket_bits
    # stays empty -> rank == 0.  Without the rank>0 gate this could otherwise
    # spuriously add cap_mismatch to `flags` alongside `unseparable`.
    rows = _campaign_with_close_references()
    g, _ = ag.analyze_rows(rows, "shared")
    assert g["rank"] == 0
    assert "cap_mismatch" not in g["flags"]


# ---------------------------------------------------------------------------
# Final-review fix wave, item 17: write_tables reuses analyze_rows's cached
# verdicts (never recomputes bit_verdicts without G-D applied), and the
# output tables gain the columns/rows item 14 asks for.
# ---------------------------------------------------------------------------
def test_write_tables_fills_new_columns_and_reuses_the_cache(tmp_path):
    rows = _bitscan_campaign_with_nc(462.0)   # b6 excluded by G-D; includes calib0
    for r in (1, 2, 3):
        for k, t in enumerate((120, 120, 120, 300, 480, 700, 800)):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, float(t), rnd=r,
                             nlines=2 ** k))
            rows.append(row("ladder", "shared", f"H{k}", "cold", 2 ** k, float(t) + 50.0, rnd=r,
                             nlines=2 ** k))
        for n in range(1, 5):
            for lap in range(1, 8):
                t = 120.0 if n <= 4 else 700.0
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, t, rnd=r, lap=lap, nlines=n))
        rows.append(row("pairscan", "shared", "b7^b8", "warm", 512, 120.5, rnd=r, nlines=8))
    g, rows = ag.analyze_rows(rows, "shared")
    ag.write_tables(str(tmp_path), "shared", rows, g)

    import csv as _csv
    with open(tmp_path / "ladder.csv") as fh:
        ladder_rows = list(_csv.DictReader(fh))
    assert ladder_rows and all(r["t_cold_ns"] != "" for r in ladder_rows)

    with open(tmp_path / "wayscan.csv") as fh:
        way_rows = list(_csv.DictReader(fh))
    assert way_rows and all(r["t_op_ns"] != "" for r in way_rows)

    with open(tmp_path / "triple.csv") as fh:
        triple_rows = list(_csv.DictReader(fh))
    assert any(r["bits"].startswith("t_star=") and r["round"] == "all" for r in triple_rows)

    with open(tmp_path / "bitscan.csv") as fh:
        bit_rows = list(_csv.DictReader(fh))
    # b6 was excluded by G-D in every round -- it must never appear here,
    # which only holds if write_tables reused the G-D-aware cached verdicts
    # rather than recomputing bit_verdicts() without `bad`.
    assert not any(r["bit"] == "6" for r in bit_rows)

    with open(tmp_path / "pairscan.csv") as fh:
        pair_rows = list(_csv.DictReader(fh))
    assert any(r["round"] == "all" for r in pair_rows)
    assert any(r["round"] != "all" for r in pair_rows)


# ---------------------------------------------------------------------------
# Final-review fix wave, item 15: a synthetic full E1 campaign end-to-end.
# ---------------------------------------------------------------------------
def _e1_campaign_rows():
    """calib0, 8 triples, bitscan (10 bucket bits PA[15:6] at ~120 = t_hit,
    11 kernel bits PA[26:16] at ~850 = F(T*)), ladder (LRU shape: H0-H2 hit
    at 120, H3-H6 thrash at 850), pairscan (all 45 pairs among the bucket
    bits, independent, at ~120), wayscan (LRU shape: N<=4 hit at 120, N>=5
    thrash at 850, W = 4), nc twins flat throughout -- the textbook E1
    geometry (spec §6): B = 10 bits, rank 10, W = 4, cap_check = 4096.
    2026-08-25: the 8-line redesign moves F(T*) into the kernel cluster and
    the LRU-like replacement makes the ladder/wayscan a single step at the
    W boundary, not a gradual ramp (spec 3.4's smoke-#1 finding)."""
    rows = []
    bucket_bits = list(range(6, 16))     # PA[15:6], 10 bits
    kernel_bits = list(range(16, 27))    # PA[26:16], 11 bits (+ T* = 27,28,29 implicitly kernel)
    triples = [(t, t - 1, t - 2) for t in range(29, 21, -1)]   # 29..22 -> 8 sliding triples

    for r in (1, 2, 3):
        rows.append(row("calib0", "shared", "C0", "warm", 64, 120.0, rnd=r))
        rows.append(row("calib0", "shared", "C0", "cold", 1, 420.0, rnd=r))
        rows.append(row("calib0", "nc", "C0", "warm", 64, 420.0, rnd=r))

        for (a, b, c) in triples:
            name = f"T{a}.{b}.{c}"
            rows.append(row("triple", "shared", name, "warm", 512, 850.0, rnd=r, nlines=8))
            rows.append(row("triple", "nc", name, "warm", 512, 420.0, rnd=r, nlines=8))

        for b in bucket_bits:
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 120.0 + b * 0.1, rnd=r, nlines=8))
            rows.append(row("bitscan", "nc", f"b{b}", "warm", 512, 420.0, rnd=r, nlines=8))
        for b in kernel_bits:
            rows.append(row("bitscan", "shared", f"b{b}", "warm", 512, 850.0 + b * 0.1, rnd=r, nlines=8))
            rows.append(row("bitscan", "nc", f"b{b}", "warm", 512, 420.0, rnd=r, nlines=8))

        for k, t in ((0, 120.0), (1, 120.0), (2, 120.0), (3, 850.0), (4, 850.0), (5, 850.0), (6, 850.0)):
            rows.append(row("ladder", "shared", f"H{k}", "warm", 64 * 2 ** k, t, rnd=r, nlines=2 ** k))
            rows.append(row("ladder", "nc", f"H{k}", "warm", 64 * 2 ** k, 420.0, rnd=r, nlines=2 ** k))

        for i in range(len(bucket_bits)):
            for j in range(i + 1, len(bucket_bits)):
                a, b = bucket_bits[i], bucket_bits[j]
                rows.append(row("pairscan", "shared", f"b{a}^b{b}", "warm", 512,
                                 120.0 + (a + b) * 0.05, rnd=r, nlines=8))

        for n in range(1, 17):
            t = 120.0 if n <= 4 else 850.0
            for lap in range(1, 8):
                rows.append(row("wayscan", "shared", f"W{n}", "lap", n, t, rnd=r, lap=lap, nlines=n))
                rows.append(row("wayscan", "nc", f"W{n}", "lap", n, 420.0, rnd=r, lap=lap, nlines=n))
    return rows


def test_e2e_e1_campaign_is_consistent():
    rows = _e1_campaign_rows()
    g, _ = ag.analyze_rows(rows, "shared")
    assert g["verdict"] == "consistent", (g["verdict"], g["flags"])
    assert g["rank"] == 10
    assert g["W"] == 4
    assert g["cap_check"] == 4096
    assert g["t_star"] == [29, 28, 27]
    assert g["k_star"][:3] == g["t_star"]
    assert not g["invalid_cells"]
    assert "nc_unflat" not in g["flags"]
