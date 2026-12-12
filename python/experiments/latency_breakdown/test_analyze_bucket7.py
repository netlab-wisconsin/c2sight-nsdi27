#!/usr/bin/env python3
"""Offline validation for analyze_bucket7 against real captured device-read traces.

No hardware needed — these traces are committed fixtures. Run:
    python3 python/experiments/latency_breakdown/test_analyze_bucket7.py

The device-read REQ/RET cut is validated against three known captures. The
ground truth (measured 2026-07-06) is that a caching device read commits its
line state (CLST install beat, ip=I->S/E/M src=dev) in the MIDDLE of the op:
REQ (issue->beat) carries the corner variation, RET (beat->complete) is a
near-constant device-local tail. Exactly half the ops re-touch an already
resident line (self-hit) and produce NO beat — those must be separated, not
counted as REQ=0.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from analyze_bucket7 import parse_clst, chain_device_reads, corner_report, pctl  # noqa: E402
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
from hdm_trace_lib import load_trace  # noqa: E402

ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))

# (path, expected with_beat, expected no_beat, REQ median range, RET median range)
FIXTURES = [
    (os.path.join(ROOT, "log/hdm_trace_test/trace_HDM.S0_I.CXL_R.csv"),
     4, 4, (365, 395), (228, 240)),
    (os.path.join(ROOT, "log/hdm_trace_20260630_185339/HDM.S1_E.CXL_R-shared/trace_HDM.S1_E.CXL_R.csv"),
     32, 32, (390, 415), (228, 240)),
    (os.path.join(ROOT, "log/hdm_trace_20260630_185339/HDM.S1_S.CXL_R-shared/trace_HDM.S1_S.CXL_R.csv"),
     32, 32, (325, 350), (228, 240)),
]

fails = []


def check(cond, msg):
    print(("  PASS " if cond else "  FAIL ") + msg)
    if not cond:
        fails.append(msg)


def test_parse_clst():
    print("test_parse_clst")
    ipo, ipf, ho, hf, src = parse_clst("ip=I->S host=?->iIS src=dev")
    check((ipo, ipf, src) == ("I", "S", "dev"), f"install beat parsed: {(ipo, ipf, ho, hf, src)}")
    ipo, ipf, ho, hf, src = parse_clst("ip=M->I host=I->I src=host")
    check((ipo, ipf, src) == ("M", "I", "host"), f"host-snoop beat parsed: {(ipo, ipf, src)}")


def test_pctl():
    print("test_pctl")
    xs = [10, 20, 30, 40]
    check(abs(pctl(xs, 50) - 25) < 1e-9, f"median of [10,20,30,40] = {pctl(xs, 50)}")
    check(pctl([], 50) is None, "pctl([]) is None")


def test_fixtures():
    for path, wb, nb, req_rng, ret_rng in FIXTURES:
        name = os.path.basename(path)
        print(f"test_fixture {name}")
        if not os.path.isfile(path):
            check(False, f"fixture missing: {path}")
            continue
        rows = load_trace(path)
        ops = chain_device_reads(rows)
        with_beat = [o for o in ops if o["req_ns"] is not None]
        no_beat = [o for o in ops if o["req_ns"] is None]
        check(len(with_beat) == wb, f"with_beat={len(with_beat)} (expect {wb})")
        check(len(no_beat) == nb, f"no_beat={len(no_beat)} (expect {nb})")
        rep = corner_report(path)
        check(req_rng[0] <= rep["req_med"] <= req_rng[1],
              f"REQ median {rep['req_med']:.1f} in {req_rng}")
        check(ret_rng[0] <= rep["ret_med"] <= ret_rng[1],
              f"RET median {rep['ret_med']:.1f} in {ret_rng}")
        # every install beat must be an I->{S,E,M} device transition
        classes = {o["install_class"] for o in with_beat}
        check(classes <= {"S", "E", "M"}, f"install classes {classes} subset of S/E/M")


if __name__ == "__main__":
    test_parse_clst()
    test_pctl()
    test_fixtures()
    print()
    if fails:
        print(f"FAILED ({len(fails)}):")
        for m in fails:
            print("  -", m)
        sys.exit(1)
    print("ALL PASS")
