#!/usr/bin/env python3
"""Offline validation for the python/re analyzers on synthetic PT/CSV input.

No hardware, no root: these are the plan's (§12) parser/crossing/verdict
fixtures. Run via `python3 -m pytest python -q` (make check) or directly.

The analyzers may only parse `PT key=value` lines and CSVs, so every fixture
here is a handful of synthetic PT lines or synthetic CSV rows, exactly as a
C tool would have written them.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import analyze_cache_geom as cg  # noqa: E402
import analyze_rsf as rs  # noqa: E402
import analyze_rsf_ways as rw  # noqa: E402
import analyze_rsf_xstruct as xs  # noqa: E402
import analyze_xstruct as edtd  # noqa: E402
import analyze_sf_conflict_ways as fc  # noqa: E402
from re_common import parse_pt  # noqa: E402


# ---------------------------------------------------------------------------
# PT parsing (synthetic lines, 3-5 per fixture)
# ---------------------------------------------------------------------------


def test_parse_pt_numeric_and_string():
    assert parse_pt("PT suite=cache_geom mode=llc_ways target=3 min_group=15 "
                    "evict_pct=100.0 hot_ns=22 llc_ns=47 cold_ns=117 verdict=ok") == {
        "suite": "cache_geom", "mode": "llc_ways", "target": 3.0,
        "min_group": 15.0, "evict_pct": 100.0, "hot_ns": 22.0,
        "llc_ns": 47.0, "cold_ns": 117.0, "verdict": "ok"}
    assert parse_pt("PT label=run N=262144 mean=505 med=491 p90=823 slow=52.3")["slow"] == 52.3
    assert parse_pt("PT step0 cls=sT s0_ipq=0.92 s1_snp=0.88 s1_read_ns=612")["cls"] == "sT"
    assert parse_pt("PT snoopcha socket=1 total=321 hot_cha=14 hot_frac=0.11 n_sig_cha=22")[
        "n_sig_cha"] == 22.0
    assert parse_pt("PT suite=rsf_xstruct mode=rsf-vs-llc fill_kind=fill_hdm N=524288 "
                    "rsf_victim_evict_pct=93.2 llc_victim_survive_pct=44.1 "
                    "llc_victim_med_ns=131")["rsf_victim_evict_pct"] == 93.2
    assert parse_pt("junk without equals") == {}
    assert parse_pt("") == {}


# ---------------------------------------------------------------------------
# cache_geom verdicts
# ---------------------------------------------------------------------------


def _llc_rows(*mins, evict=100.0):
    rows = []
    for t, mn in enumerate(mins):
        for trial in range(3):
            rows.append({"target_id": t, "trial": trial, "min_group": mn,
                         "evict_pct": evict, "hot_ns": 22.0, "llc_ns": 47.0,
                         "cold_ns": 117.0, "verdict": "ok"})
    return rows


def test_llc_ways_modal_15_is_ok():
    res = cg.llc_ways_verdict(_llc_rows(*[15] * 8))
    assert res["llc_ways_estimate"] == 15
    assert res["verdict"] == "ok"


def test_llc_ways_modal_14_still_accepted():
    res = cg.llc_ways_verdict(_llc_rows(*[14] * 8))
    assert res["verdict"] == "ok"
    assert "replacement noise" in " ".join(res["notes"])


def test_llc_ways_modal_20_is_inconclusive():
    res = cg.llc_ways_verdict(_llc_rows(*[20] * 8))
    assert res["verdict"] == "inconclusive"


def test_llc_ways_wide_spread_is_inconclusive():
    res = cg.llc_ways_verdict(_llc_rows(*([15] * 4 + [11, 11, 24, 24])))
    assert res["verdict"] == "inconclusive"


def _sf_rows(curve):
    """curve: {target: [(n, drop), ...]} -> sf-size rows."""
    rows = []
    for t, pts in curve.items():
        for n, drop in pts:
            rows.append({"group": t, "target_id": t, "n_private_e": n,
                         "drop_pct": drop, "p50_ns": 30.0, "p90_ns": 120.0,
                         "hot_ns": 22.0, "llc_ns": 47.0, "cold_ns": 117.0})
    return rows


def test_sf_size_stable_threshold():
    curve = {t: [(n, 0.0 if n < 24 else 100.0) for n in range(0, 41, 4)]
             for t in range(4)}
    res = cg.sf_size_thresholds(_sf_rows(curve))
    assert res["sf_threshold"] == 24
    assert res["verdict"] == "apparent_sf_ways"


def test_sf_size_never_drops_is_inconclusive():
    curve = {t: [(n, 0.0) for n in range(0, 41, 4)] for t in range(4)}
    res = cg.sf_size_thresholds(_sf_rows(curve))
    assert res["verdict"] == "inconclusive"


def test_sf_size_unstable_thresholds_is_inconclusive():
    curve = {0: [(n, 0.0 if n < 16 else 100.0) for n in range(0, 41, 4)],
             1: [(n, 0.0 if n < 36 else 100.0) for n in range(0, 41, 4)],
             2: [(n, 0.0 if n < 24 else 100.0) for n in range(0, 41, 4)],
             3: [(n, 0.0 if n < 28 else 100.0) for n in range(0, 41, 4)]}
    res = cg.sf_size_thresholds(_sf_rows(curve))
    assert res["verdict"] == "inconclusive"


def _matrix_rows(drop_fn, ed_max=8, td_max=8):
    rows = []
    for kind in ("private_e", "llc"):
        for e in range(ed_max + 1):
            for t in range(td_max + 1):
                rows.append({"target_kind": kind, "n_ed": e, "n_td": t,
                             "drop_pct": drop_fn(kind, e, t), "p50_ns": 50.0})
    return rows


def test_matrix_fit_independent():
    # Wide ranges: a slanted mix a*e+(1-a)*t cannot separate a pure-e step
    # (any a<1 smears the e<5 rows across the t axis), so the true axis wins.
    def drop(kind, e, t):
        x = e if kind == "private_e" else t
        return 100.0 if x >= 5 else 0.0
    res = cg.matrix_model_fit(_matrix_rows(drop, ed_max=12, td_max=24))
    assert res["best_model"] == "independent"
    assert res["fit_score"] >= 0.5


def test_matrix_fit_shared_total():
    def drop(kind, e, t):
        return 100.0 if e + t >= 7 else 0.0
    res = cg.matrix_model_fit(_matrix_rows(drop))
    assert res["best_model"] == "shared_total"
    assert res["fit_score"] >= 0.5


def test_matrix_requires_both_target_kinds():
    rows = [{"target_kind": "llc", "n_ed": 0, "n_td": 0, "drop_pct": 0.0}]
    res = cg.matrix_model_fit(rows)
    assert res["best_model"] == "inconclusive"


# ---------------------------------------------------------------------------
# rsf verdicts
# ---------------------------------------------------------------------------


def test_capacity_crossing_bracket():
    rows = [{"label": "run", "N": n, "MiB": n * 64 / 1048576.0,
             "mean_ns": 100.0, "med_ns": 100.0, "p90_ns": 120.0,
             "slow_pct": 0.0 if n < 262144 else 80.0}
            for n in (0, 65536, 131072, 196608, 262144, 327680, 393216)]
    c = rs.capacity_crossing(rows)
    assert c["cross_N"] == 262144
    assert c["prev_N"] == 196608
    assert abs(c["cross_MiB"] - 16.0) < 0.5


def test_capacity_no_crossing():
    rows = [{"N": n, "MiB": 0.0, "slow_pct": 0.0} for n in range(0, 5)]
    assert rs.capacity_crossing(rows) is None


def test_rsf_lazy_verdict_all_three_conditions():
    rows = [
        {"class": "uT", "snoop_per_probe": 0.05, "lat_med_ns": 620.0},
        {"class": "hT", "snoop_per_probe": 0.95, "lat_med_ns": 180.0},
        {"class": "sT", "snoop_per_probe": 0.90, "lat_med_ns": 610.0},
        {"class": "cL", "snoop_per_probe": 0.88, "lat_med_ns": 605.0},
    ]
    res = rs.rsf_lazy_verdict(rows)
    assert res["verdict"] == "lazy"


def test_rsf_lazy_failed_positive_control_is_inconclusive():
    rows = [
        {"class": "uT", "snoop_per_probe": 0.70, "lat_med_ns": 620.0},
        {"class": "hT", "snoop_per_probe": 0.75, "lat_med_ns": 180.0},
        {"class": "sT", "snoop_per_probe": 0.72, "lat_med_ns": 610.0},
        {"class": "cL", "snoop_per_probe": 0.71, "lat_med_ns": 605.0},
    ]
    assert rs.rsf_lazy_verdict(rows)["verdict"] == "inconclusive"


def test_rsf_lazy_entries_die_is_not_lazy():
    rows = [
        {"class": "uT", "snoop_per_probe": 0.05, "lat_med_ns": 620.0},
        {"class": "hT", "snoop_per_probe": 0.95, "lat_med_ns": 180.0},
        {"class": "sT", "snoop_per_probe": 0.10, "lat_med_ns": 610.0},
        {"class": "cL", "snoop_per_probe": 0.08, "lat_med_ns": 605.0},
    ]
    assert rs.rsf_lazy_verdict(rows)["verdict"] == "not_lazy"


def test_rsf_location_distributed_and_concentrated():
    dist = [{"socket": 1, "cha": i, "delta_snoop": 10.0, "total_frac": 0.05}
            for i in range(20)]
    assert rs.rsf_location_verdict(dist)["verdict"] == "distributed"
    conc = [{"socket": 1, "cha": 14, "delta_snoop": 200.0, "total_frac": 0.9}]
    assert rs.rsf_location_verdict(conc)["verdict"] == "concentrated"


def test_rsf_optime_summary():
    rows = []
    for op, cls, ns in (("opA_S0read", "uT", 700.0), ("opA_S0read", "sT", 620.0),
                        ("opB_S1read", "uT", 500.0), ("opB_S1read", "sT", 580.0)):
        rows += [{"op": op, "cls": cls, "idx": i, "ns": ns} for i in range(6)]
    res = rs.rsf_optime_summary(rows)
    assert res["event29_stale_snoop_ns"] == 80.0
    assert res["event30_install_ns"] == 80.0


# ---------------------------------------------------------------------------
# rsf_xstruct verdicts
# ---------------------------------------------------------------------------


def _arm(kind, survive_fn, pressure_fn=None, ns=(0, 1, 2, 3)):
    rows = []
    for n in ns:
        r = {"fill_kind": kind, "N": n,
             "llc_victim_survive_pct": survive_fn(n),
             "warm_survive_pct": survive_fn(n),
             "rsf_victim_evict_pct": 95.0 if pressure_fn is None else pressure_fn(n)}
        rows.append(r)
    return rows


def test_xstruct_shared_with_control():
    arms = [("fill_hdm", _arm("fill_hdm", lambda n: 95.0 if n == 0 else 30.0)),
            ("fill_dram1", _arm("fill_dram1", lambda n: 95.0))]
    res = xs.rsf_vs_llc_verdict(arms)
    assert res["verdict"] == "shared"


def test_xstruct_separate_with_control():
    arms = [("fill_hdm", _arm("fill_hdm", lambda n: 95.0)),
            ("fill_dram1", _arm("fill_dram1", lambda n: 95.0))]
    assert xs.rsf_vs_llc_verdict(arms)["verdict"] == "separate"


def test_xstruct_no_control_is_inconclusive():
    arms = [("fill_hdm", _arm("fill_hdm", lambda n: 95.0 if n == 0 else 30.0))]
    assert xs.rsf_vs_llc_verdict(arms)["verdict"] == "inconclusive"


def test_xstruct_control_also_drops_is_generic():
    arms = [("fill_hdm", _arm("fill_hdm", lambda n: 95.0 if n == 0 else 30.0)),
            ("fill_dram1", _arm("fill_dram1", lambda n: 95.0 if n == 0 else 40.0))]
    assert xs.rsf_vs_llc_verdict(arms)["verdict"] == "generic_confound"


def test_xstruct_pressure_never_engaged_is_inconclusive():
    arms = [("fill_hdm", _arm("fill_hdm", lambda n: 95.0 if n == 0 else 30.0,
                              pressure_fn=lambda n: 5.0)),
            ("fill_dram1", _arm("fill_dram1", lambda n: 95.0))]
    assert xs.rsf_vs_llc_verdict(arms)["verdict"] == "inconclusive"


def test_xstruct_hitme_uses_hit_rate_signal():
    arms = [("fill_hdm", _arm("fill_hdm", lambda n: 95.0 if n == 0 else 30.0)),
            ("fill_dram1", _arm("fill_dram1", lambda n: 95.0))]
    res = xs.rsf_vs_hitme_verdict(arms)
    assert res["verdict"] == "shared"
    assert res["mode"] == "rsf_vs_hitme"


# ---------------------------------------------------------------------------
# local_sf capacity (SF_SIZE_SHARED_POOL_PLAN.md)
# ---------------------------------------------------------------------------

import analyze_local_sf_capacity as lc  # noqa: E402


def _lc_e_rows(drop_fn, sf_fn, llcv_fn=None, ctrl="none", steps=range(0, 84, 4)):
    """Synthetic e-only rows: N_E ladder, per-fn drop%/sf_evictions/llc_victims."""
    rows = []
    for mib in steps:
        r = {"ctrl": ctrl, "N_E_MiB": float(mib),
             "private_drop_pct": drop_fn(mib),
             "p50_ns": 25.0 + drop_fn(mib) * 0.9,
             "p90_ns": 30.0 + drop_fn(mib) * 1.0,
             "sf_evictions": sf_fn(mib),
             "llc_victims": llcv_fn(mib) if llcv_fn else 0.0,
             "sf_lookup_e": 200.0 - drop_fn(mib), "sf_lookup_s": 0.0,
             "reps": 7, "n_helpers": 31}
        rows.append(r)
    return rows


def test_e_only_clean_knee_is_ok():
    # drop knee 36..44, SF evictions from 40 — a textbook capacity arm, and
    # all controls clean
    drop = lambda x: 0.0 if x < 36 else (100.0 if x > 44 else (x - 36) * 12.5)
    sf = lambda x: max(0.0, (x - 40.0) * 10000.0)
    llcv = lambda x: max(0.0, (x - 28.0) * 8000.0)  # LLC knee below the SF knee
    rows = _lc_e_rows(drop, sf, llcv, "none")
    rows += _lc_e_rows(lambda x: 2.0, lambda x: 0.0, lambda x: 0.0, "clflush")
    rows += _lc_e_rows(lambda x: 1.0, lambda x: 0.0, lambda x: 0.0, "remote")
    rows += _lc_e_rows(drop, sf, llcv, "half-helper")
    res = lc.e_only_verdict(rows)
    assert res["verdict"] == "ok", res["notes"]
    assert res["C_ED_MiB"] is not None and 36.0 <= res["C_ED_MiB"] <= 44.0
    assert res["C_ED_pmon_MiB"] is not None and 38.0 <= res["C_ED_pmon_MiB"] <= 42.0


def test_e_only_clflush_reproduces_drop_is_confounded():
    drop = lambda x: 0.0 if x < 36 else (100.0 if x > 44 else (x - 36) * 12.5)
    sf = lambda x: max(0.0, (x - 40.0) * 10000.0)
    rows = _lc_e_rows(drop, sf, None, "none")
    rows += _lc_e_rows(drop, lambda x: 0.0, None, "clflush")  # control reproduces!
    res = lc.e_only_verdict(rows)
    assert res["verdict"] == "confounded"
    assert any("clflush" in n for n in res["notes"])


def test_e_only_flat_sf_is_inconclusive():
    # drop happens but SF_EVICTION never moves: the drop is not an SF eviction
    drop = lambda x: 0.0 if x < 36 else 100.0
    rows = _lc_e_rows(drop, lambda x: 0.0, None, "none")
    res = lc.e_only_verdict(rows)
    assert res["verdict"] in ("inconclusive", "confounded")
    assert any("SF_EVICTION stayed 0" in n for n in res["notes"])


def test_e_only_no_drop_is_inconclusive():
    rows = _lc_e_rows(lambda x: 3.0, lambda x: 0.0, None, "none")
    res = lc.e_only_verdict(rows)
    assert res["verdict"] == "inconclusive"


def _lc_llc_rows(drop_fn, llcv_fn, sf_fn=None, ctrl="none", steps=range(0, 104, 4)):
    rows = []
    for mib in steps:
        r = {"ctrl": ctrl, "N_LLC_MiB": float(mib),
             "llc_drop_pct": drop_fn(mib),
             "p50_ns": 50.0 + drop_fn(mib) * 0.6,
             "p90_ns": 60.0 + drop_fn(mib) * 0.7,
             "llc_victims": llcv_fn(mib),
             "sf_evictions": sf_fn(mib) if sf_fn else 0.0,
             "reps": 7, "n_helpers": 31}
        rows.append(r)
    return rows


def test_llc_only_clean_knee_is_ok():
    drop = lambda x: 0.0 if x < 28 else (100.0 if x > 36 else (x - 28) * 12.5)
    llcv = lambda x: max(0.0, (x - 30.0) * 9000.0)
    rows = _lc_llc_rows(drop, llcv, None, "none")
    rows += _lc_llc_rows(lambda x: 2.0, lambda x: 0.0, None, "clflush")
    res = lc.llc_only_verdict(rows)
    assert res["verdict"] == "ok", res["notes"]
    assert res["C_TD_MiB"] is not None and 28.0 <= res["C_TD_MiB"] <= 36.0


def _lc_matrix_rows(priv_fn, llc_fn):
    rows = []
    for ne in range(0, 65, 8):
        for nl in range(0, 65, 8):
            rows.append({"ctrl": "none", "N_E_MiB": float(ne),
                         "N_LLC_MiB": float(nl),
                         "private_drop_pct": priv_fn(ne, nl),
                         "llc_drop_pct": llc_fn(ne, nl),
                         "sf_evictions": priv_fn(ne, nl) * 1000.0,
                         "llc_victims": llc_fn(ne, nl) * 1000.0,
                         "reps": 7})
    return rows


def test_matrix_independent_model_wins():
    # private drops with N_E only, llc drops with N_LLC only
    priv = lambda ne, nl: 0.0 if ne < 32 else (100.0 if ne > 48 else (ne - 32) * 6.25)
    llc = lambda ne, nl: 0.0 if nl < 24 else (100.0 if nl > 40 else (nl - 24) * 6.25)
    res = lc.matrix_verdict(_lc_matrix_rows(priv, llc))
    assert res["best_model"] == "independent", res["notes"]
    assert res["fit_score"] > 0.5


def test_matrix_shared_total_model_wins():
    # both surfaces follow N_E + N_LLC: a diagonal boundary
    priv = lambda ne, nl: 0.0 if ne + nl < 40 else (100.0 if ne + nl > 56
                                                    else (ne + nl - 40) * 6.25)
    llc = lambda ne, nl: priv(ne, nl)
    res = lc.matrix_verdict(_lc_matrix_rows(priv, llc))
    assert res["best_model"] == "shared_total", res["notes"]


def test_matrix_partial_sharing_wins():
    # private boundary at N_E + 0.5*N_LLC = 40, llc at 0.5*N_E + N_LLC = 40
    priv = lambda ne, nl: 0.0 if ne + 0.5 * nl < 40 else 100.0
    llc = lambda ne, nl: 0.0 if 0.5 * ne + nl < 40 else 100.0
    res = lc.matrix_verdict(_lc_matrix_rows(priv, llc))
    assert res["best_model"] in ("shared_partial", "shared_total"), res["notes"]
    assert res["fit_score"] > 0.5


def test_matrix_flat_is_inconclusive():
    res = lc.matrix_verdict(_lc_matrix_rows(lambda ne, nl: 5.0, lambda ne, nl: 3.0))
    assert res["best_model"] == "inconclusive"


# ---------------------------------------------------------------------------
# local_sf cha-dist (specs/local_sf_cha_distribution.md)
# ---------------------------------------------------------------------------

import analyze_local_sf_cha_dist as cd  # noqa: E402


def _cd_rows(node, hot_chas, steps=(0, 40, 44, 48, 52, 56, 64), reps=5,
             ctrl="main", all_chas=range(34), drop=71.8, ctrl_hot=False):
    """Synthetic per-CHA rows: hot CHAs get SF_EVICTION deltas at/above the
    48 MiB cliff, everyone else 0. Other events are 0 everywhere. The drop
    curve steps at 48 MiB so the node3 mirror has a 50 % crossing in range.
    @ctrl_hot makes a control arm reproduce the signal (the failing-control
    fixture)."""
    rows = []
    for step in steps:
        for rep in range(reps):
            for cha in all_chas:
                delta = 1000.0 + 7.0 * cha if (
                    step >= 48 and cha in hot_chas
                    and (ctrl == "main" or ctrl_hot)) else 0.0
                rows.append({"node": node, "ctrl": ctrl,
                             "N_E_MiB": float(step), "rep": rep, "cha": cha,
                             "event": "SF_EVICTION", "delta": delta,
                             "private_drop_pct": (drop if ctrl == "main"
                                                  and step >= 48 else 0.0),
                             "private_p50_ns": 54.0, "private_p90_ns": 59.0})
    return rows


def test_cha_dist_noise_floor():
    assert cd.noise_floor([0.0] * 20) == 100.0
    # sparse spikes cannot move the MAD (median of mostly-zero deviations)
    assert cd.noise_floor([0.0] * 18 + [500.0, 500.0]) == 100.0
    # a genuinely elevated control floor survives the 100-count clamp:
    # median 205, MAD 5 -> 205 + 25
    assert cd.noise_floor([200.0] * 5 + [210.0] * 5) == 230.0
    assert cd.noise_floor([]) == 100.0


def test_cha_dist_stats_concentrated_on_half():
    deltas = {c: (1000.0 + c if c < 17 else 0.0) for c in range(34)}
    st = cd.distribution_stats(deltas, floor=100.0, n_active_socket=34)
    assert st["active_cha"] == 17
    assert st["n_cha_90pct"] == 16        # ceil(0.9 * 17) hot CHAs
    assert st["top_half_frac"] >= 0.99    # top 17 = all hot
    assert set(st["hot_cha_ids"]) == set(range(17))  # delta-sorted, not id-sorted
    assert 0.0 <= st["gini"] <= 1.0


def test_cha_dist_verdict_snc_cluster():
    rows = _cd_rows(2, set(range(17))) + _cd_rows(2, set(), ctrl="clflush")
    rows += _cd_rows(3, set(range(17, 34))) + _cd_rows(3, set(), ctrl="clflush")
    res = cd.cha_dist_verdict(rows, n_active=34)
    assert res["verdict"] == "snc_cluster", res["notes"]
    assert res["overlap_jaccard_node2_node3"] == 0.0
    assert res["controls"]["clflush_ok"] is True
    assert res["controls"]["node3_mirror_ok"] is True
    assert res["node2"]["active_cha_at_48"] == 17


def test_cha_dist_verdict_socket_spread():
    rows = _cd_rows(2, set(range(34))) + _cd_rows(2, set(), ctrl="clflush")
    rows += _cd_rows(3, set(range(34))) + _cd_rows(3, set(), ctrl="clflush")
    res = cd.cha_dist_verdict(rows, n_active=34)
    assert res["verdict"] == "socket_spread", res["notes"]
    assert res["overlap_jaccard_node2_node3"] > 0.9


def test_cha_dist_verdict_one_cha_dominates_is_skewed():
    rows = _cd_rows(2, {5}) + _cd_rows(2, set(), ctrl="clflush")
    res = cd.cha_dist_verdict(rows, n_active=34)
    assert res["verdict"] == "skewed_inconclusive", res["notes"]
    assert any("top_cha_frac" in n for n in res["notes"])


def test_cha_dist_verdict_clflush_reproduces_is_skewed():
    rows = _cd_rows(2, set(range(17)))
    rows += _cd_rows(2, set(range(17)), ctrl="clflush", ctrl_hot=True)
    res = cd.cha_dist_verdict(rows, n_active=34)
    assert res["verdict"] == "skewed_inconclusive", res["notes"]
    assert res["controls"]["clflush_ok"] is False


def test_cha_dist_verdict_asymmetric_active_sets_are_skewed():
    # node2 hot everywhere, node3 hot on half: the requester-local artifact
    # pattern (node2's helpers span both clusters), must not read as spread
    rows = _cd_rows(2, set(range(34))) + _cd_rows(2, set(), ctrl="clflush")
    rows += _cd_rows(3, set(range(17))) + _cd_rows(3, set(), ctrl="clflush")
    res = cd.cha_dist_verdict(rows, n_active=34)
    assert res["verdict"] == "skewed_inconclusive", res["notes"]
    assert any("asymmetric" in n for n in res["notes"])


def test_cha_dist_verdict_no_rows_is_skewed():
    res = cd.cha_dist_verdict([])
    assert res["verdict"] == "skewed_inconclusive"


# ---------------------------------------------------------------------------
# sf_conflict_ways verdicts (specs/local_sf_conflict_ways_probe.md §9/§14)
# ---------------------------------------------------------------------------


def _fcw_rows(*specs, **kw):
    """specs: (final_N, verdict) tuples; kw pads every row."""
    rows = []
    for t, (n, v) in enumerate(specs):
        row = {"target_id": t, "final_N": n, "verdict": v,
               "final_evict_pct": 95.0, "minus1_evict_pct": 10.0,
               "empty_evict_pct": 0.0}
        row.update(kw)
        rows.append(row)
    return rows


def test_fcw_modal_smallest_on_tie():
    assert fc.modal_of([24, 23, 23, 25, 25]) == 23
    assert fc.modal_of([]) is None
    assert fc.modal_of([17]) == 17


def test_fcw_verdict_ok_tight_modal():
    res = fc.suite_verdict(_fcw_rows(*[(24, "ok")] * 12 + [(14, "confounded")]))
    assert res["verdict"] == "ok", res["notes"]
    assert res["modal_N"] == 24
    assert res["ok_targets"] == 12


def test_fcw_verdict_confounded_targets_drag_the_spread():
    # 12 ok at N=24 but 4 confounded at N=14: usable=16, within=12 -> 75 %
    rows = _fcw_rows(*[(24, "ok")] * 12 + [(14, "confounded")] * 4)
    res = fc.suite_verdict(rows)
    assert res["verdict"] == "ok"
    # too many small-N confounded targets: 8 ok + 6 confounded@14 ->
    # within=8/14 = 57 % -> spread too wide
    res = fc.suite_verdict(_fcw_rows(*[(24, "ok")] * 8 + [(14, "confounded")] * 6))
    assert res["verdict"] == "inconclusive", res["notes"]


def test_fcw_verdict_few_ok_is_inconclusive():
    res = fc.suite_verdict(_fcw_rows(*[(24, "ok")] * 4 +
                                     [(0, "candidate_construction_failed")] * 4))
    assert res["verdict"] == "inconclusive"


def test_fcw_verdict_modal_at_confound_floor_is_confounded():
    res = fc.suite_verdict(_fcw_rows(*[(16, "ok")] * 10))
    assert res["verdict"] == "confounded"
    assert any("confound floor" in n for n in res["notes"])


def test_fcw_verdict_helper_cap_is_confounded():
    rows = _fcw_rows(*[(24, "ok")] * 8 + [(0, "helper_l2_cap_exceeded")] * 2)
    res = fc.suite_verdict(rows)
    assert res["verdict"] == "confounded"
    assert any("L2 caps" in n for n in res["notes"])


def test_fcw_verdict_construction_failed_majority():
    rows = _fcw_rows(*[(24, "ok")] * 2 +
                     [(0, "candidate_construction_failed")] * 8)
    res = fc.suite_verdict(rows)
    assert res["verdict"] == "candidate_construction_failed"


def test_fcw_verdict_no_rows_is_inconclusive():
    res = fc.suite_verdict([])
    assert res["verdict"] == "inconclusive"
    assert res["modal_N"] is None


def test_fcw_verdict_ok_spread_within_one():
    # 10 ok at 23/24/25: modal 24, all within +/- 1
    res = fc.suite_verdict(_fcw_rows(
        *([(24, "ok")] * 4 + [(23, "ok")] * 3 + [(25, "ok")] * 3)))
    assert res["verdict"] == "ok"
    assert res["modal_N"] == 24
    assert res["N_min"] == 23 and res["N_max"] == 25


def _fcw_agg_rows(*ks, **kw):
    """Aggregate-pressure target rows: final_N=0, first-K eviction in
    initial_K (what the C tool's aggregate path writes)."""
    rows = []
    for t, k in enumerate(ks):
        row = {"target_id": t, "final_N": 0,
               "verdict": "aggregate_pressure_hit",
               "initial_K": k, "initial_evict_pct": 100.0,
               "final_evict_pct": 0.0, "minus1_evict_pct": 0.0,
               "empty_evict_pct": 0.0}
        row.update(kw)
        rows.append(row)
    return rows


def test_fcw_verdict_all_aggregate_hits_is_aggregate_pressure():
    rows = _fcw_agg_rows(*([524288] * 10 + [1048576] * 6))
    res = fc.suite_verdict(rows)
    assert res["verdict"] == "aggregate_pressure", res["notes"]
    assert res["aggregate_pressure_targets"] == 16
    assert res["agg_knee_K_modal"] == 524288
    assert res["agg_knee_MiB_modal"] == 32.0
    assert res["agg_knee_K_min"] == 524288
    assert res["agg_knee_K_max"] == 1048576
    assert res["agg_evict_pct_min"] == 100.0
    assert res["modal_N"] is None
    assert any("NOT an apparent-way" in n for n in res["notes"])
    assert any("apparent ways NOT reported" in n for n in res["notes"])


def test_fcw_verdict_ok_with_aggregate_keeps_ok_and_notes_it():
    # per-set construction succeeded for 8 targets; 2 fell to the aggregate
    # ladder — the ok verdict stands for the ok subset, the note says so
    rows = _fcw_rows(*([(24, "ok")] * 8)) + _fcw_agg_rows(524288, 1048576)
    res = fc.suite_verdict(rows)
    assert res["verdict"] == "ok"
    assert res["aggregate_pressure_targets"] == 2
    assert any("excluded from the apparent-way" in n for n in res["notes"])


def test_fcw_verdict_no_rows_has_no_agg_keys():
    res = fc.suite_verdict([])
    assert res["verdict"] == "inconclusive"
    assert "aggregate_pressure_targets" not in res


def test_fcw_agg_stride_knees_ignores_other_phases():
    attempts = []
    for s in (1, 2):
        for K, p in ((16384, 0.0), (262144, 9.0), (524288, 100.0),
                     (1572864, 100.0)):
            attempts.append({"phase": "initial_large", "stride": s,
                             "K": K, "evict_pct": p})
    attempts += [{"phase": "initial", "stride": 0, "K": 1024,
                  "evict_pct": 0.0},
                 {"phase": "shrink", "stride": 0, "K": 2048,
                  "evict_pct": 100.0}]
    knees = fc.agg_stride_knees(attempts)
    assert sorted(knees) == [1, 2]
    assert knees[1]["knee_K"] == 524288
    assert knees[2]["max_K"] == 1572864 and knees[2]["max_K_pct"] == 100.0
    text = fc.agg_stride_table_text(knees)
    assert "| 1 | 524288 | 32.0 | 1572864 | 100 |" in text
    assert fc.agg_stride_table_text({}) == ""


def test_fcw_agg_stride_knees_no_hit_is_none():
    attempts = [{"phase": "initial_large", "stride": 3, "K": 16384,
                 "evict_pct": 0.0},
                {"phase": "initial_large", "stride": 3, "K": 32768,
                 "evict_pct": 9.0}]
    knees = fc.agg_stride_knees(attempts)
    assert knees[3]["knee_K"] is None
    assert "—" in fc.agg_stride_table_text(knees)


def _fcw_cap_rows(*ns):
    """aggregate_capacity rows: final_N = the stalled chunked-shrink size."""
    rows = []
    for t, n in enumerate(ns):
        row = {"target_id": t, "final_N": n, "verdict": "aggregate_capacity",
               "initial_K": 524288, "initial_evict_pct": 100.0,
               "final_evict_pct": 0.0, "minus1_evict_pct": 0.0,
               "empty_evict_pct": 0.0, "initial_order": "stride_addr_aggregate"}
        rows.append(row)
    return rows


def test_fcw_verdict_all_capacity_is_aggregate_capacity():
    rows = _fcw_cap_rows(*([524288] * 10 + [786432] * 6))
    res = fc.suite_verdict(rows)
    assert res["verdict"] == "aggregate_capacity", res["notes"]
    assert res["aggregate_capacity_targets"] == 16
    assert res["modal_N"] is None
    assert any("capacity-driven" in n for n in res["notes"])
    assert any("apparent ways NOT reported" in n for n in res["notes"])


def test_fcw_ok_from_aggregate_start_gets_provenance_note():
    rows = _fcw_rows(*([(24, "ok")] * 8),
                     initial_order="stride_addr_aggregate")
    res = fc.suite_verdict(rows)
    assert res["verdict"] == "ok"
    assert any("aggregate ladder" in n for n in res["notes"])


def test_fcw_ok_from_per_set_has_no_provenance_note():
    rows = _fcw_rows(*([(24, "ok")] * 8))
    res = fc.suite_verdict(rows)
    assert res["verdict"] == "ok"
    assert not any("aggregate ladder" in n for n in res["notes"])


def test_fcw_confound_n_off_for_pure_llc_campaign():
    llc = _fcw_rows(*([(15, "ok")] * 12), candidate_state="llc")
    assert fc.confound_n_for(llc) == 0
    assert fc.confound_n_for(_fcw_rows(*([(15, "ok")] * 12))) == fc.CONFOUND_N
    assert fc.confound_n_for([]) == fc.CONFOUND_N


def test_fcw_llc_modal_at_15_is_ok():
    rows = _fcw_rows(*([(15, "ok")] * 10 + [(16, "ok")] * 2),
                     candidate_state="llc")
    res = fc.suite_verdict(rows, confound_n=0)
    assert res["verdict"] == "ok", res["notes"]
    assert res["modal_N"] == 15


def test_fcw_sf_modal_at_15_stays_confounded():
    rows = _fcw_rows(*([(15, "ok")] * 10))
    res = fc.suite_verdict(rows)
    assert res["verdict"] == "confounded"


def test_fcw_candidate_state_of():
    llc = _fcw_rows(*([(15, "ok")] * 2), candidate_state="llc")
    sf = _fcw_rows(*([(15, "ok")] * 2))
    assert fc.candidate_state_of(llc) == "llc"
    assert fc.candidate_state_of(sf) == "sf"
    assert fc.candidate_state_of(llc + sf) == "mixed"


# ---------------------------------------------------------------------------
# local-SF silent-eviction readout verdicts (two rails: SF_E + SNOOPS_SENT)
# ---------------------------------------------------------------------------

import analyze_local_sf_silent_evict as se  # noqa: E402


def _se_cal(cls, thrash, drop, n=5):
    return [{"class": cls, "thrash_mib": thrash, "rep": r, "n_lines": 4096,
             "owner_reread_p50_ns": 40.0, "owner_reread_p90_ns": 60.0,
             "owner_drop_pct": drop, "hot_ns": 30.0, "llc_ns": 55.0,
             "cold_ns": 140.0} for r in range(n)]


def _se_probe(cls, thrash=16, n=5, sf_e=0.0, lat=130.0, sf_ev=0.0, snoop=1.0):
    return [{"class": cls, "thrash_mib": thrash, "rep": r, "n_lines": 4096,
             "lat_p50_ns": lat, "lat_p90_ns": lat * 1.3, "drop_pct": 90.0,
             "sf_e": sf_e, "snoop_sent": snoop, "sf_eviction": sf_ev,
             "llc_victims": 0.0, "hot_ns": 30.0, "llc_ns": 55.0,
             "cold_ns": 140.0} for r in range(n)]


def _se_clean_calib():
    return (_se_cal("hT", 0, 5.0)
            + _se_cal("sT", 8, 90.0) + _se_cal("sT", 16, 96.0)
            + _se_cal("sT", 32, 97.0))


def _se_clean_probe(sT_sf_e=0.95, sT_lat=135.0, sT_snoop=0.2,
                    cL_sf_e=0.9, cL_snoop=1.0):
    """Mirrors the measured rails: uT ~0.9 SF_E / ~1.0 snoop, hT ~2.0 / ~0."""
    rows = (_se_probe("uT", 8, sf_e=0.9, lat=130.0, snoop=1.0)
            + _se_probe("uT", 16, sf_e=0.9, lat=130.0, snoop=1.0)
            + _se_probe("uT", 32, sf_e=0.9, lat=130.0, snoop=1.0)
            + _se_probe("hT", 8, sf_e=2.0, lat=60.0, snoop=0.0)
            + _se_probe("hT", 16, sf_e=2.0, lat=60.0, snoop=0.0)
            + _se_probe("hT", 32, sf_e=2.0, lat=60.0, snoop=0.0)
            + _se_probe("sT", 8, sf_e=sT_sf_e, lat=sT_lat, snoop=sT_snoop)
            + _se_probe("sT", 16, sf_e=sT_sf_e, lat=sT_lat, snoop=sT_snoop)
            + _se_probe("sT", 32, sf_e=sT_sf_e, lat=sT_lat, snoop=sT_snoop)
            + _se_probe("cL", 8, sf_e=cL_sf_e, lat=132.0, snoop=cL_snoop)
            + _se_probe("cL", 16, sf_e=cL_sf_e, lat=132.0, snoop=cL_snoop)
            + _se_probe("cL", 32, sf_e=cL_sf_e, lat=132.0, snoop=cL_snoop))
    return rows


def test_se_no_calibration_is_calibration_failed():
    res = se.silent_evict_verdict([], _se_clean_probe())
    assert res["verdict"] == "calibration_failed"
    assert any("calibration" in n for n in res["notes"])


def test_se_ht_control_fails_is_calibration_failed():
    cal = _se_cal("hT", 0, 60.0) + _se_cal("sT", 16, 95.0)
    res = se.silent_evict_verdict(cal, _se_clean_probe())
    assert res["verdict"] == "calibration_failed"
    assert any("hT" in n for n in res["notes"])


def test_se_no_thrash_evicts_is_calibration_failed():
    cal = _se_cal("hT", 0, 5.0) + _se_cal("sT", 8, 10.0)
    res = se.silent_evict_verdict(cal, _se_clean_probe())
    assert res["verdict"] == "calibration_failed"
    assert any("thrash" in n for n in res["notes"])


def test_se_lazy_stale_entry_both_rails_agree():
    cal = _se_clean_calib()
    rows = _se_clean_probe(sT_sf_e=1.8, sT_snoop=0.2, sT_lat=135.0)
    res = se.silent_evict_verdict(cal, rows)
    assert res["verdict"] == "lazy_stale_entry"
    assert res["thrash_mib"] == 8   # the smallest valid thrash size wins
    assert abs(res["probe"]["hT_sf_e_per_line"] - 2.0) < 0.01
    assert res["calibration"]["hT_owner_private_hit_pct"] == 95.0


def test_se_eager_cleanup_both_rails_agree():
    cal = _se_clean_calib()
    rows = _se_clean_probe(sT_sf_e=0.9, sT_snoop=0.9, sT_lat=132.0)
    res = se.silent_evict_verdict(cal, rows)
    assert res["verdict"] == "eager_cleanup"


def test_se_rails_conflict_is_inconclusive():
    """The 2026-08-15 shape: snoop rail says lazy, SF_E rail reads uT."""
    cal = _se_clean_calib()
    rows = _se_clean_probe(sT_sf_e=0.85, sT_snoop=0.2, sT_lat=135.0)
    res = se.silent_evict_verdict(cal, rows)
    assert res["verdict"] == "inconclusive"
    assert any("rails conflict" in n for n in res["notes"])


def test_se_weak_positive_control_is_inconclusive():
    cal = _se_clean_calib()
    rows = (_se_probe("uT", 16, sf_e=0.9, lat=130.0, snoop=1.0)
            + _se_probe("hT", 16, sf_e=1.0, lat=60.0, snoop=0.0)
            + _se_probe("sT", 16, sf_e=1.8, lat=135.0, snoop=0.2)
            + _se_probe("cL", 16, sf_e=0.9, lat=132.0, snoop=1.0))
    res = se.silent_evict_verdict(cal, rows)
    assert res["verdict"] == "inconclusive"
    assert any("positive control" in n for n in res["notes"])


def test_se_dirty_clflush_control_blocks_verdicts():
    cal = _se_clean_calib()
    rows = _se_clean_probe(sT_sf_e=1.8, sT_snoop=0.2, sT_lat=135.0,
                           cL_sf_e=0.3)
    res = se.silent_evict_verdict(cal, rows)
    assert res["verdict"] == "inconclusive"
    assert any("cL control" in n for n in res["notes"])


def test_se_sT_latency_tracks_hT_is_inconclusive():
    cal = _se_clean_calib()
    rows = _se_clean_probe(sT_sf_e=1.8, sT_snoop=0.2, sT_lat=65.0)
    res = se.silent_evict_verdict(cal, rows)
    assert res["verdict"] == "inconclusive"
    assert any("tracks hT" in n for n in res["notes"])


def test_se_capacity_eviction_guard_notes():
    cal = _se_clean_calib()
    rows = _se_clean_probe(sT_sf_e=1.8, sT_snoop=0.2, sT_lat=135.0)
    # swap the thrash-16 sT rows for ones with heavy SF_EVICTION
    rows = [r for r in rows
            if not (r["class"] == "sT" and r["thrash_mib"] == 16)]
    rows += _se_probe("sT", 16, sf_e=1.8, lat=135.0, sf_ev=0.2, snoop=0.2)
    res = se.silent_evict_verdict(cal, rows)
    # thrash 16 is poisoned but thrash 8 still decides lazy
    assert res["verdict"] == "lazy_stale_entry"
    assert res["thrash_mib"] == 8


def test_se_no_probe_rows_is_inconclusive():
    res = se.silent_evict_verdict(_se_clean_calib(), [])
    assert res["verdict"] == "inconclusive"
    assert any("probe.csv" in n for n in res["notes"])


# ---------------------------------------------------------------------------
# rsf apparent-way campaign (spec 2026-08-16-rsf-apparent-ways-ds.zh.md)
# ---------------------------------------------------------------------------


def _rsf_arm(kind, stride, cross_mib):
    crossing = None
    if cross_mib is not None:
        crossing = {"cross_N": int(cross_mib * 16384), "cross_MiB": cross_mib,
                    "prev_MiB": cross_mib - 2.0, "slow_pct_at_cross": 60.0,
                    "n_points": 13}
    return {"kind": kind, "stride": stride, "crossing": crossing}


def test_rsf_ways_stage_a_stride_scaled():
    arms = {
        "hdm_stride1": _rsf_arm("hdm", 1, 17.6),
        "hdm_stride2": _rsf_arm("hdm", 2, 8.8),
        "hdm_stride4": _rsf_arm("hdm", 4, 4.4),
        "hdm_stride1_b": _rsf_arm("hdm", 1, 18.2),   # A/B/A within 20%
        "dram_stride1": _rsf_arm("dram", 1, None),
        "dram_stride2": _rsf_arm("dram", 2, None),
    }
    res = rw.stage_a_verdict(arms)
    assert res["verdict"] == "stride_scaled"
    assert res["ratios"]["stride2_vs_1"] == 2.0


def test_rsf_ways_stage_a_generic_effect():
    arms = {"hdm_stride1": _rsf_arm("hdm", 1, 17.6),
            "dram_stride1": _rsf_arm("dram", 1, 10.0)}
    assert rw.stage_a_verdict(arms)["verdict"] == "generic_effect"


def test_rsf_ways_stage_a_no_stride_signal():
    arms = {"hdm_stride1": _rsf_arm("hdm", 1, 17.6),
            "hdm_stride2": _rsf_arm("hdm", 2, 17.0),
            "hdm_stride1_b": _rsf_arm("hdm", 1, 17.8),
            "dram_stride1": _rsf_arm("dram", 1, None)}
    assert rw.stage_a_verdict(arms)["verdict"] == "no_stride_signal"


def test_rsf_ways_stage_a_aba_missing_is_inconclusive():
    arms = {"hdm_stride1": _rsf_arm("hdm", 1, 17.6),
            "hdm_stride2": _rsf_arm("hdm", 2, 8.8),
            "dram_stride1": _rsf_arm("dram", 1, None)}
    assert rw.stage_a_verdict(arms)["verdict"] == "inconclusive"


def test_rsf_ways_stage_a_aba_drift_is_inconclusive():
    arms = {"hdm_stride1": _rsf_arm("hdm", 1, 17.6),
            "hdm_stride2": _rsf_arm("hdm", 2, 8.8),
            "hdm_stride1_b": _rsf_arm("hdm", 1, 24.0),  # 36% drift
            "dram_stride1": _rsf_arm("dram", 1, None)}
    assert rw.stage_a_verdict(arms)["verdict"] == "inconclusive"


def _gate_arm(kind, empty, agg):
    rows = ([{"case": "empty", "slow_pct": e} for e in empty] +
            [{"case": "aggregate", "slow_pct": a} for a in agg])
    return {"kind": kind, "rows": rows}


def test_rsf_ways_gate_passed():
    arms = {"hdm_gate": _gate_arm("hdm", [1.0, 2.0], [90.0, 95.0]),
            "dram_gate": _gate_arm("dram", [0.0, 0.0], [5.0, 8.0])}
    assert rw.gate_verdict(arms)["verdict"] == "batch_reset_passed"


def test_rsf_ways_gate_failed_empty_noisy():
    arms = {"hdm_gate": _gate_arm("hdm", [20.0, 25.0], [90.0, 95.0]),
            "dram_gate": _gate_arm("dram", [0.0, 0.0], [5.0, 8.0])}
    assert rw.gate_verdict(arms)["verdict"] == "batch_reset_failed"


def test_rsf_ways_gate_failed_aba_drift():
    arms = {"hdm_gate": _gate_arm("hdm", [1.0, 20.0], [90.0, 95.0]),
            "dram_gate": _gate_arm("dram", [0.0, 0.0], [5.0, 8.0])}
    assert rw.gate_verdict(arms)["verdict"] == "batch_reset_failed"


def test_rsf_ways_gate_failed_missing_dram_twin():
    arms = {"hdm_gate": _gate_arm("hdm", [1.0, 2.0], [90.0, 95.0])}
    assert rw.gate_verdict(arms)["verdict"] == "batch_reset_failed"


def test_rsf_ways_suite_mapping():
    assert rw.suite_of("stride_scaled", "batch_reset_passed", "single_victim_gate_pass",
                       "attack_gate_passed") == "aggregate_stride_apparent"
    assert rw.suite_of("stride_scaled", "batch_reset_failed", "single_victim_gate_failed",
                       None) == "aggregate_stride_apparent"
    assert rw.suite_of("no_stride_signal", "batch_reset_passed", None, None) == "rsf_cap_only"
    assert rw.suite_of("generic_effect", None, None, None) == "generic_effect"
    assert rw.suite_of(None, "batch_reset_failed", None, None) == "batch_reset_failed"
    assert rw.suite_of(None, "batch_reset_failed", "single_victim_gate_failed", None) == "single_victim_gate_failed"
    assert rw.suite_of(None, "batch_reset_passed", "single_victim_gate_pass", "attack_gate_failed") == "attack_gate_failed"
    assert rw.suite_of(None, "batch_reset_passed", "single_victim_gate_pass", "attack_gate_passed") == "inconclusive"


def _scan_row(stable, rep_count=63):
    return {"victim_id": 0, "rep_count": rep_count, "empty_slow_pct": 0.0,
            "stable": stable}


def test_rsf_ways_victim_scan_pass():
    rows = [_scan_row(2, 190)] * 16 + [_scan_row(1, 190)] * 100
    res = rw.victim_scan_verdict(rows)
    assert res["verdict"] == "single_victim_gate_pass"
    assert res["counts"]["stable"] == 116


def test_rsf_ways_victim_scan_weak():
    rows = [_scan_row(2, 190)] * 6 + [_scan_row(0)] * 100
    assert rw.victim_scan_verdict(rows)["verdict"] == "single_victim_gate_weak"


def test_rsf_ways_victim_scan_failed():
    rows = [_scan_row(1, 190)] * 3 + [_scan_row(0)] * 200
    assert rw.victim_scan_verdict(rows)["verdict"] == "single_victim_gate_failed"


def test_rsf_ways_victim_scan_no_rows():
    assert rw.victim_scan_verdict([])["verdict"] == "single_victim_gate_failed"


def _attack_arm(kind, victim_rows):
    rows = []
    for vid, sets in victim_rows.items():
        for setname, (slow, delta) in sets.items():
            rows.append({"victim_id": vid, "set": setname, "slow_pct": slow,
                         "delta_pp": delta, "label": f"{kind}_attack_v{vid}"})
    return {"kind": kind, "rows": rows}


def test_rsf_ways_attack_passed():
    arms = {"hdm": _attack_arm("hdm", {
                "3": {"empty": (1.0, 0.0), "aggregate_48m": (92.0, 91.0)}}),
            "dram": _attack_arm("dram", {
                "3": {"empty": (0.0, 0.0), "aggregate_48m": (1.0, 1.0)}})}
    res = rw.attack_verdict(arms)
    assert res["verdict"] == "attack_gate_passed"
    assert res["passing_victims"] == ["3"]


def test_rsf_ways_attack_failed_no_hit():
    arms = {"hdm": _attack_arm("hdm", {
                "3": {"empty": (1.0, 0.0), "aggregate_48m": (55.0, 54.0)}}),
            "dram": _attack_arm("dram", {
                "3": {"empty": (0.0, 0.0), "aggregate_48m": (1.0, 1.0)}})}
    assert rw.attack_verdict(arms)["verdict"] == "attack_gate_failed"


def test_rsf_ways_attack_failed_dram_dirty():
    arms = {"hdm": _attack_arm("hdm", {
                "3": {"empty": (1.0, 0.0), "aggregate_48m": (92.0, 91.0)}}),
            "dram": _attack_arm("dram", {
                "3": {"empty": (0.0, 0.0), "aggregate_48m": (30.0, 30.0)}})}
    assert rw.attack_verdict(arms)["verdict"] == "attack_gate_failed"


def test_rsf_ways_attack_missing_dram():
    arms = {"hdm": _attack_arm("hdm", {
                "3": {"empty": (1.0, 0.0), "aggregate_48m": (92.0, 91.0)}})}
    assert rw.attack_verdict(arms)["verdict"] == "attack_gate_failed"


# ---------------------------------------------------------------------------
# rsf ways conflict search + shrink
# ---------------------------------------------------------------------------


def _conf_row(tid, verdict, min_group=0, empty=1.0):
    return {"target_id": tid, "empty_pct": empty, "min_group": min_group,
            "init_kind": "aggregate_48m", "init_K": 786432,
            "init_evict_pct": 95.0, "min_evict_pct": 95.0, "verdict": verdict}


def test_rsf_ways_conflict_direct():
    rows = [_conf_row(t, "ok", min_group=8 + (t % 3)) for t in range(8)]
    res = rw.conflict_verdict(rows)
    assert res["verdict"] == "direct_apparent_ways"
    assert res["apparent_ways"] == 9


def test_rsf_ways_conflict_few_ok_is_inconclusive():
    rows = [_conf_row(t, "ok", min_group=8) for t in range(4)]
    assert rw.conflict_verdict(rows)["verdict"] == "inconclusive"


def test_rsf_ways_conflict_aggregate_only():
    rows = [_conf_row(t, "aggregate_capacity") for t in range(4)]
    assert rw.conflict_verdict(rows)["verdict"] == "candidate_construction_failed"


def test_rsf_ways_conflict_no_rows():
    assert rw.conflict_verdict([])["verdict"] == "candidate_construction_failed"


def test_rsf_ways_conflict_spread_gate():
    rows = [_conf_row(t, "ok", min_group=8 + 6 * (t % 2)) for t in range(8)]
    assert rw.conflict_verdict(rows)["verdict"] == "inconclusive"


# ------------------------------------------------- analyze_xstruct (ED/TD) --
# The counting model that turns a 120-cell drop matrix into two capacities.
# These fixtures are what separates "no floating ways" (W_dir = W_ED + W_LLC)
# from "[Y19]'s two floating ways" (W_dir smaller by F), so they are pinned
# offline rather than only by a run's report line.


def _edtd_matrix(w_ed, w_llc, ms=(1, 5, 10, 15, 16),
                 ns=(0, 12, 24, 25, 26, 28, 31, 35, 39, 43)):
    return [{"m": m, "n": n, "drop": edtd.model_drop(m, n, w_ed, w_llc)}
            for m in ms for n in ns]


def test_edtd_model_no_death_while_the_ed_still_fits():
    # The whole verdict: below the ED's capacity nothing can reach the LLC set.
    for n in range(0, 26):
        assert edtd.model_drop(15, n, 25, 15) == 0.0


def test_edtd_model_migration_is_one_line_per_rung():
    assert edtd.model_drop(15, 26, 25, 15) == 100.0 / 15
    assert edtd.model_drop(15, 31, 25, 15) == 100.0 * 6 / 15
    assert edtd.model_drop(15, 43, 25, 15) == 100.0


def test_edtd_model_td_overflow_baseline():
    # 16 lines in a 15-way set: exactly one is dead before any pressure.
    assert edtd.model_drop(16, 0, 25, 15) == 100.0 / 16


def test_edtd_fit_recovers_a_hard_partition():
    fit = edtd.fit_capacities(_edtd_matrix(25, 15))
    assert (fit["w_ed"], fit["w_llc"], fit["w_dir"]) == (25, 15, 40)
    assert fit["rms_pct"] < 1e-9


def test_edtd_fit_recovers_floating_ways():
    # A pool three ways short of the sum reads back as a smaller W_dir, which
    # is exactly how F would announce itself.
    fit = edtd.fit_capacities(_edtd_matrix(22, 15))
    assert fit["w_dir"] == 37


def test_edtd_no_migration_region_is_the_readout():
    cells = _edtd_matrix(25, 15, ms=(1, 5, 10, 15))
    assert edtd.max_drop_below(cells, 25)[0] == 0.0
    shared = _edtd_matrix(22, 15, ms=(1, 5, 10, 15))
    assert edtd.max_drop_below(shared, 25)[0] > 0.0


def test_edtd_crossing_never_is_none_not_zero():
    assert edtd.crossing([(0, 0.0), (24, 0.4), (25, 1.0)]) is None
    assert edtd.crossing([(0, 0.0), (24, 0.0), (25, 100.0)]) == 24.5
