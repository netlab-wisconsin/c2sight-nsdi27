#!/usr/bin/env python3
"""Unit tests for hdm_pmon_lib + analyze_hdm_hostdir (Probe A/C).
Run: cd python/experiments/latency_breakdown && python3 test_hdm_pmon_lib.py"""
# The lib half of what these tests exercise lives in python/lib/.
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.join(_os.path.dirname(_os.path.abspath(__file__)),
                                  "..", "..", "lib"))

import os, tempfile, hdm_pmon_lib as L

PMON = ("PMON case=HDM.S0_S.CXL_R-nc pmon_reps=6 replay_samples=8 "
        "hitme_lookup=180.0[10,300] hitme_lookup_s0=170.0[5,290] hitme_lookup_s1=10.0[0,20] "
        "hitme_hit=2.0[0,5] dir_update=5.0[0,9] osb_bcst=32.0[10,60] "
        "snoops_sent_all=170.0[100,240] top_socket=0 top_cha=12 top_cha_net=170.0\n")


def mk(case_line, into=None):
    d = into or tempfile.mkdtemp()
    open(os.path.join(d, "run.log"), "w").write(case_line)
    return d


def test_parse():
    p = L.parse_pmon(mk(PMON))
    assert p["case"] == "HDM.S0_S.CXL_R-nc"
    assert p["hitme_lookup"] == 180.0 and p["hitme_hit"] == 2.0    # mean before '['
    assert L.corner_of(p) == ("HDM", "S0", "S")                    # socket kept in key
    assert abs(L.hitrate(p) - (100.0 * 2.0 / 180.0)) < 1e-6


def test_missing():
    assert L.parse_pmon(tempfile.mkdtemp()) is None                # no run.log


def test_load_run_socket_distinct():
    # regression for the socket-collision bug: S0 and S1 HDM holders must NOT collide.
    base = tempfile.mkdtemp()
    for sub, node in (("HDM_S0S", "S0"), ("HDM_S1S", "S1")):
        d = os.path.join(base, sub); os.makedirs(d)
        mk(f"PMON case=HDM.{node}_S.CXL_R pmon_reps=6 replay_samples=8 "
           f"hitme_lookup=180[0,9] hitme_hit=2[0,9] snoops_sent_all=170[0,9] top_socket=0\n", d)
    run = L.load_run(base)
    assert ("HDM", "S0", "S") in run and ("HDM", "S1", "S") in run   # both survive
    assert len(run) == 2


def test_probe_a():
    import analyze_hdm_hostdir as A
    # HDM: many lookups, ~1% hit, low dir_update -> COARSE. DRAM: high hit -> FINE.
    run = {
        ("HDM", "S0", "S"): {"case": "HDM.S0_S", "hitme_lookup": 180.0, "hitme_hit": 2.0,
                             "dir_update": 5.0, "osb_bcst": 32.0, "snoops_sent_all": 170.0},
        ("S0", "S0", "S"):  {"case": "S0.S0_S", "hitme_lookup": 500.0, "hitme_hit": 205.0,
                             "dir_update": 235.0, "osb_bcst": 238.0, "snoops_sent_all": 237.0},
    }
    a = A.probe_a(run)
    assert a[("HDM", "S0", "S")]["verdict"] == "coarse/host-resolve"
    assert a[("S0", "S0", "S")]["verdict"] == "fine-directory"


def test_probe_c_state_correlated():
    import analyze_hdm_hostdir as A
    run = {
        ("HDM", "CXL", "I"): {"case": "HDM.CXL_I", "snoops_sent_all": 10.0},
        ("HDM", "S0", "S"):  {"case": "HDM.S0_S", "snoops_sent_all": 170.0},
        ("HDM", "S0", "M"):  {"case": "HDM.S0_M", "snoops_sent_all": 180.0},
    }
    assert "state-correlated" in A.probe_c(run)["verdict"]


def test_probe_c_blind():
    import analyze_hdm_hostdir as A
    run = {("HDM", "S0", k): {"case": "HDM.S0_" + k, "snoops_sent_all": v}
           for k, v in {"I": 100.0, "S": 105.0, "M": 110.0}.items()}
    assert "blind" in A.probe_c(run)["verdict"]


def test_probe_c_floor():
    # regression for the no-absolute-floor bug: flat near-zero must NOT read as 'blind'.
    import analyze_hdm_hostdir as A
    run = {("HDM", "S0", k): {"case": "HDM.S0_" + k, "snoops_sent_all": v}
           for k, v in {"I": 0.1, "S": 0.2, "M": 0.15}.items()}
    assert "inconclusive" in A.probe_c(run)["verdict"]


def test_probe_c_no_i():
    # regression for the missing-I bug: no I corner must NOT yield spurious state-correlated.
    import analyze_hdm_hostdir as A
    run = {("HDM", "S0", "S"): {"case": "HDM.S0_S", "snoops_sent_all": 50.0},
           ("HDM", "S0", "M"): {"case": "HDM.S0_M", "snoops_sent_all": 180.0}}
    v = A.probe_c(run)["verdict"]
    assert "state-correlated" not in v and "no I" in v


if __name__ == "__main__":
    for fn in [test_parse, test_missing, test_load_run_socket_distinct, test_probe_a,
               test_probe_c_state_correlated, test_probe_c_blind, test_probe_c_floor,
               test_probe_c_no_i]:
        fn(); print("PASS", fn.__name__)
    print("ALL PASS")
