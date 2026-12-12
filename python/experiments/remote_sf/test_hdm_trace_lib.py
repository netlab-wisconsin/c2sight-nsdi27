#!/usr/bin/env python3
"""Unit tests for hdm_trace_lib + analyze_hdm_perop.
Run: cd python/experiments/latency_breakdown && python3 test_hdm_trace_lib.py"""
# The lib half of what these tests exercise lives in python/lib/.
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.join(_os.path.dirname(_os.path.abspath(__file__)),
                                  "..", "..", "lib"))

import os, tempfile, hdm_trace_lib as L

BASE = 0x111be0140  # page base line; page = [BASE, BASE+64)

TRACE = """ts_cycles,ts_ns,source,sub,dir,addr,detail,seq,id
100,250.0,TGEN,0,0,0x111be0141,issue dir=R hint=0x2 target_hdm=1 bypass=0,1,7
110,275.0,HDM,0,0,0x111be0141,AR,2,7
120,300.0,HDM,1,0,0x0,R resp=0,3,7
130,325.0,HDM,2,1,0x111be0141,AW wpartial=0,4,7
140,350.0,HDM,0,0,0x102007f0e,AR,5,9
150,375.0,TGEN,1,0,0x111be0142,complete dir=R resp=0,6,7
"""

# Legacy 8-column trace (captured before the id column was added).
TRACE_LEGACY = """ts_cycles,ts_ns,source,sub,dir,addr,detail,seq
100,250.0,TGEN,0,0,0x111be0141,issue dir=R hint=0x2 target_hdm=1 bypass=0,1
110,275.0,HDM,0,0,0x111be0141,AR,2
150,375.0,TGEN,1,0,0x111be0142,complete dir=R resp=0,6
"""


def run_dir(trace=TRACE):
    d = tempfile.mkdtemp()
    open(os.path.join(d, "trace_HDM.CXL_I.CXL_R.csv"), "w").write(trace)
    open(os.path.join(d, "run.log"), "w").write(
        "TRACE case=HDM.CXL_I.CXL_R file=x test_line_addr=0x%x hdm_addr_en=0\n" % BASE)
    return d


def test_load_and_base():
    d = run_dir()
    rows = L.load_trace(L.find_trace(d))
    assert len(rows) == 6
    assert L.page_base(d) == BASE
    h = L.hdm_beats(rows)
    assert [b["phase"] for b in h] == ["AR", "R", "AW", "AR"]
    assert h[0]["id"] == 7


def test_legacy_8col():
    d = run_dir(TRACE_LEGACY)
    rows = L.load_trace(L.find_trace(d))
    assert len(rows) == 3
    h = L.hdm_beats(rows)
    assert h[0]["phase"] == "AR" and h[0]["id"] is None
    w = L.device_op_windows(rows, slack=0)
    assert len(w) == 1 and w[0]["addr"] == BASE + 1


def test_classify():
    d = run_dir()
    base = L.page_base(d)
    h = L.hdm_beats(L.load_trace(L.find_trace(d)))
    assert L.classify(h[0], base) == "DATA"    # AR on-page
    assert L.classify(h[1], base) == "NOADDR"  # R response
    assert L.classify(h[2], base) == "DATA"    # AW on-page
    assert L.classify(h[3], base) == "OTHER"   # AR off-page (background)


def test_device_windows():
    d = run_dir()
    rows = L.load_trace(L.find_trace(d))
    w = L.device_op_windows(rows, slack=0)
    assert len(w) == 1
    assert w[0]["t0"] == 100 and w[0]["t1"] == 150
    assert w[0]["addr"] == BASE + 1 and w[0]["hint"] == 0x2 and w[0]["dir"] == 0
    inw = L.beats_in_window(L.hdm_beats(rows), w[0]["t0"], w[0]["t1"])
    assert len(inw) == 4  # the off-page AR at ts=140 is inside the window too


def test_perop():
    import analyze_hdm_perop as A
    d = run_dir()
    r = A.analyze_corner(d)
    assert r is not None and r["corner"] == "HDM.CXL_I.CXL_R"
    assert len(r["ops"]) == 1
    op = r["ops"][0]
    # in-window: DATA AR + DATA AW on +1, NOADDR R, OTHER AR (background)
    assert op["cls"]["DATA_AR"] == 1 and op["cls"]["DATA_AW"] == 1
    assert op["cls"]["OTHER_AR"] == 1 and op["cls"]["NOADDR"] == 1
    assert op["lines"][1] == ["AR", "AW"]   # same-line sequence on offset +1


def test_phases():
    d = run_dir()
    open(os.path.join(d, "phases_HDM.CXL_I.CXL_R.csv"), "w").write(
        "phase,t_start_cycles,t_end_cycles\ncontrol,0,90\nseed,90,99\nmeasure,99,200\n")
    ph = L.load_phases(d, "HDM.CXL_I.CXL_R")
    assert L.phase_of(100, ph) == "measure" and L.phase_of(50, ph) == "control"
    import analyze_hdm_perop as A
    r = A.analyze_corner(d)
    assert r["ops"][0]["phase"] == "measure"   # the issue at ts=100


def run_host_dir():
    """A host-op corner: the trace carries control-phase device writes (so
    device_op_windows() is non-empty), a host_win CSV with the real host op, and an
    on-page HDM AR/AW inside that host window. Reproduces the host-window-fallback bug."""
    d = tempfile.mkdtemp()
    corner = "S0.S0_I.S0_R"
    trace = ("ts_cycles,ts_ns,source,sub,dir,addr,detail,seq,id\n"
             "100,250.0,TGEN,0,1,0x111be0141,issue dir=W hint=0x1 target_hdm=1 bypass=0,1,1\n"
             "110,275.0,TGEN,1,1,0x111be0142,complete dir=W resp=0,2,1\n"
             "5000,12500.0,HDM,0,0,0x%x,AR,3,5\n"
             "5010,12525.0,HDM,2,1,0x%x,AW wpartial=0,4,5\n") % (BASE + 5, BASE + 5)
    open(os.path.join(d, "trace_%s.csv" % corner), "w").write(trace)
    pa = (BASE + 5) << 6
    open(os.path.join(d, "host_win_%s.csv" % corner), "w").write(
        "case,op_idx,line_idx,pa,t_start_cycles,t_end_cycles\n"
        "%s,0,5,0x%x,4990,5020\n" % (corner, pa))
    open(os.path.join(d, "run.log"), "w").write(
        "TRACE case=%s file=x test_line_addr=0x%x hdm_addr_en=0\n" % (corner, BASE))
    return d, corner


def test_host_op_fallback():
    import analyze_hdm_perop as A
    d, corner = run_host_dir()
    r = A.analyze_corner(d)
    assert r["corner"] == corner
    # must bracket the 1 host op, NOT the always-present control-phase device writes
    assert len(r["ops"]) == 1
    op = r["ops"][0]
    assert op["src"] == "host"
    assert op["cls"]["DATA_AR"] == 1 and op["cls"]["DATA_AW"] == 1
    assert op["lines"][5] == ["AR", "AW"]


if __name__ == "__main__":
    for fn in [test_load_and_base, test_legacy_8col, test_classify,
               test_device_windows, test_perop, test_phases, test_host_op_fallback]:
        fn(); print("PASS", fn.__name__)
    print("ALL PASS")
