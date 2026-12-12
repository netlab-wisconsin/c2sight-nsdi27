"""
test_summarize_tracked -- pin ds 2026-08-25-device-tracked-driver §5.3's four
verdicts and three gates.  They are the experiment's reading rule, written
before the run; a threshold changed here is a methodology change and belongs
in the ds first.
"""
import summarize_tracked as st


def test_parse_poke_line():
    n, s, rate, g19 = st.parse_poke_line(
        "poke: n=4987 over 1.002 s = 4977/s (period 200 us, cpu 62) -> G19 ok\n")
    assert (n, s, rate, g19) == (4987, 1.002, 4977.0, True)
    assert st.parse_poke_line("poke: off\n") is None
    n, s, rate, g19 = st.parse_poke_line(
        "poke: n=100 over 1.0 s = 100/s (period 200 us, cpu 62) -> G19 FAIL")
    assert g19 is False


def test_parse_cnt_ok():
    line = ("co_run: device port 1 serialize (alloc, RdOwn, 10 Mop/s cap) 8300000 ops "
            "in the window over 1.000 s, 16000000 total, ended SUCCESS, cnt_ok=1, ran_out=1")
    assert st.parse_cnt_ok(line) == 1
    assert st.parse_cnt_ok("nothing here") is None


def test_verdict_tracked_sf():
    assert st.verdict(poke=5000, snpinv=4900, prq=5100, prq0=10, sfe=2.1e6, sfe0=15) == "TRACKED_SF"


def test_verdict_tracked_not_sf():
    # host snoops and the device re-fetches, but SF_EVICTION stays ambient at P = 22
    assert st.verdict(poke=5000, snpinv=4900, prq=5100, prq0=10, sfe=20, sfe0=15) == "TRACKED_NOT_SF"


def test_verdict_untracked_stale():
    assert st.verdict(poke=5000, snpinv=0, prq=30, prq0=10, sfe=16, sfe0=15) == "UNTRACKED_STALE"


def test_verdict_inconclusive_and_no_poke():
    # invalidated but never re-fetched: neither story fits
    assert st.verdict(poke=5000, snpinv=4900, prq=30, prq0=10, sfe=16, sfe0=15) == "INCONCLUSIVE"
    assert st.verdict(poke=0, snpinv=0, prq=0, prq0=0, sfe=16, sfe0=15) == "no-poke"


def test_parse_busy_ops():
    """G20 must divide by the time the device was ISSUING.  `dev_ops_per_s` is
    ops over the WALL window, and a `serialize` leg that finishes its finite
    TIMES early idles out the rest -- measured 2.47 Mop/s from the column
    against 6.6 Mop/s busy on the same cell (2026-08-26)."""
    line = ("G22 (residency): device 6.594 Mop/s busy = 152 ns/op against the "
            "300 ns hit bound -> ok (14809689 ops, busy 2.246 s of a 6.000 s "
            "window, ran_out=1; dev_ops_per_s column reads 2.468 Mop/s)")
    assert st.parse_busy_ops(line) == 6.594e6
    assert st.parse_busy_ops("nothing here") is None
    # the column alone would have failed G20 on a device running at 6.6 Mop/s
    assert st.gates(True, 2.468e6, 1, 0, 500)["G20"] is False
    assert st.gates(True, 6.594e6, 1, 0, 500)["G20"] is True


def test_gates():
    g = st.gates(poke_rate_ok=True, dev_ops=9.9e6, cnt_ok=1, snpinv0=0, prq0=500)
    assert g == {"G19": True, "G20": True, "G21": True}
    assert st.gates(True, 4.9e6, 1, 0, 500)["G20"] is False       # arena stopped early / slow
    assert st.gates(True, 9.9e6, 0, 0, 500)["G20"] is False       # walker did not walk the family
    assert st.gates(True, 9.9e6, 1, 3, 500)["G21"] is False       # pokes alone made CLST events
    assert st.gates(True, 9.9e6, 1, 0, 5000)["G21"] is False      # pokes alone made PRQ inserts
    assert st.gates(False, 9.9e6, 1, 0, 500)["G19"] is False


def test_no_clst_arm_gets_no_verdict(tmp_path):
    """An arm run WITHOUT --clst emits schema 6: no dev_snpinv_per_s column at
    all.  Reading that absence as snpinv = 0 would score `not tracked` and
    return UNTRACKED_STALE from an instrument that never ran -- the mistake
    this whole investigation exists to correct.  It must read NO-CLST."""
    def cell(rung0, pas):
        return {"rung0": rung0, "pass": pas, "sfe": 50.0 if pas == 4 else None,
                "prq": None if pas == 4 else 0.0, "dev_ops": 1e7, "snpinv": None,
                "h2d": None, "f_dev": None, "gate_flags": "",
                "poke": (5012, 1.002, 5001.0, True), "cnt_ok": 1}
    arm = {"name": "ctrl", "port": 0, "mode": "pressure", "nofilter": False,
           "poke_us": 200,
           "rows": [cell(True, 4), cell(True, 5), cell(False, 4), cell(False, 5)]}
    # rung-0 snpinv is absent too, so G21's "snpinv0 == 0" half is vacuous here;
    # what matters is that no tracked/untracked call is made.
    assert st.summarize_arm(arm)["verdict"] == "NO-CLST"
