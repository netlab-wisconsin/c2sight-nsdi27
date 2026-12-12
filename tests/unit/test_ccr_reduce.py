"""The reducer of doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md section 5.3.

Every test here is a rule that, if broken, still produces a publishable-looking
number:
  * the WORK-IDLE difference stays SIGNED (the old reader clamps it at 0, which
    makes every interval start above zero no matter what the machine did);
  * the two IDLE arms are averaged as RATES, not counts;
  * the BLOCK is the independent unit -- five blocks, four degrees of freedom;
  * an UNAVAILABLE counter is dropped with a status, never counted as 0;
  * BOUNDED is an upper bound, not a zero, and INVALID is an instrument
    failure, not negative memory traffic.

No hardware, no root.
"""
import csv
import importlib.util
import pathlib

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
RED = REPO / "python/experiments/cxl_corner_pmon_refresh/reduce.py"

spec = importlib.util.spec_from_file_location("ccr_reduce", RED)
red = importlib.util.module_from_spec(spec)
spec.loader.exec_module(red)

HEADER = ("schema_version,cell_id,block,pair_id,batch_id,pass_id,arm,segment,"
          "pool_id,construction_id,socket,pmu,box,event,event_config,raw_count,"
          "window_ns,n_planned,n_completed,n_validated,time_enabled_ns,"
          "time_running_ns,available,io_ok,gate_flags")


def row(cell, block, pair, arm, count, ns=20000, ncomp=16, available=1,
        seg="total", box="2", event="cas_rd", pmu="imc"):
    return (f"1,{cell},{block},{pair},0,mem,{arm},{seg},P,C,S1,{pmu},{box},"
            f"{event},0x05cf,{count},{ns},16,{ncomp if arm == 'work' else 0},0,"
            f"{ns},{ns},{available},1,ok")


def write_windows(tmp_path, rows):
    d = tmp_path / "run"
    d.mkdir(exist_ok=True)
    (d / "windows.csv").write_text(HEADER + "\n" + "\n".join(rows) + "\n")
    return d


def summary_rows(d):
    return list(csv.DictReader(open(d / "summary.csv", newline="")))


def test_signed_net_survives_a_below_background_work_arm(tmp_path):
    rows = []
    for b in range(5):
        for p in range(3):
            rows.append(row("D001", b, p, "idle_before", 100))
            rows.append(row("D001", b, p, "work", 20))       # quieter than idle
            rows.append(row("D001", b, p, "idle_after", 100))
    d = write_windows(tmp_path, rows)
    red.reduce_run(d)
    s = summary_rows(d)[0]
    assert float(s["net_mean"]) < 0, "a below-background WORK arm was clamped at 0"
    assert s["status"] == "invalid", \
        "an interval entirely below -epsilon is a broken background model"


def test_idle_arms_average_as_rates_not_counts(tmp_path):
    # before: 10 counts in 1000 ns = 0.010/ns.  after: 40 in 2000 = 0.020/ns.
    # rate mean 0.015 -> background 0.015 * 1000 = 15.  Count-averaging would
    # give 25/1500 * 1000 = 16.67 and a different answer for every unequal pair.
    rows = []
    for b in range(5):
        rows.append(row("D001", b, 0, "idle_before", 10, ns=1000))
        rows.append(row("D001", b, 0, "work", 100, ns=1000))
        rows.append(row("D001", b, 0, "idle_after", 40, ns=2000))
    d = write_windows(tmp_path, rows)
    red.reduce_run(d)
    s = summary_rows(d)[0]
    assert float(s["net_mean"]) == pytest.approx((100 - 15) / 16, rel=1e-9)


def test_block_is_the_independent_unit(tmp_path):
    # Five blocks, 30 pairs each, all identical inside a block. If the reducer
    # pooled 150 pairs the interval would be about sqrt(30) times narrower.
    per_block = [1.0, 1.2, 0.9, 1.1, 1.3]
    rows = []
    for b, v in enumerate(per_block):
        for p in range(30):
            rows.append(row("D001", b, p, "idle_before", 0))
            rows.append(row("D001", b, p, "work", 16 * v))
            rows.append(row("D001", b, p, "idle_after", 0))
    d = write_windows(tmp_path, rows)
    red.reduce_run(d)
    s = summary_rows(d)[0]
    assert int(s["n_blocks"]) == 5
    assert int(s["n_pairs"]) == 150
    mean = sum(per_block) / 5
    sd = (sum((x - mean) ** 2 for x in per_block) / 4) ** 0.5
    want_hw = red.t95(4) * sd / (5 ** 0.5)
    got_hw = float(s["ci95_hi"]) - float(s["net_mean"])
    assert got_hw == pytest.approx(want_hw, rel=1e-6)


def test_unavailable_counter_is_dropped_not_zeroed(tmp_path):
    rows = []
    for b in range(5):
        for p in range(2):
            avail = 0 if (b == 0 and p == 0) else 1
            rows.append(row("D001", b, p, "idle_before", 0))
            rows.append(row("D001", b, p, "work", 16, available=avail))
            rows.append(row("D001", b, p, "idle_after", 0))
    d = write_windows(tmp_path, rows)
    red.reduce_run(d)
    s = summary_rows(d)[0]
    assert int(s["n_pairs"]) == 9, "the unavailable pair was counted"
    assert float(s["net_mean"]) == pytest.approx(1.0), \
        "an unavailable counter was averaged in as a zero"
    assert "G_COUNTER" in s["gate_flags"]
    assert s["quotable"] == "0"


def test_bounded_is_an_upper_bound_not_a_zero(tmp_path):
    rows = []
    for b, v in enumerate([0.01, -0.01, 0.0, 0.02, -0.02]):
        rows.append(row("D001", b, 0, "idle_before", 0))
        rows.append(row("D001", b, 0, "work", 16 * v))
        rows.append(row("D001", b, 0, "idle_after", 0))
    d = write_windows(tmp_path, rows)
    rowsum, ev = red.reduce_run(d)
    s = summary_rows(d)[0]
    assert s["status"] == "bounded"
    e = [x for x in ev if x["cell_id"] == "D001"][0]
    assert "upper bound" in e["observation"]
    assert " 0/op" not in e["observation"]


def test_unmatched_arm_lengths_raise_the_null_gate(tmp_path):
    rows = []
    for b in range(5):
        rows.append(row("D001", b, 0, "idle_before", 0, ns=8000))   # 60% short
        rows.append(row("D001", b, 0, "work", 16, ns=20000))
        rows.append(row("D001", b, 0, "idle_after", 0, ns=20000))
    d = write_windows(tmp_path, rows)
    red.reduce_run(d)
    s = summary_rows(d)[0]
    assert "G_WINDOW_NULL" in s["gate_flags"]
    assert s["quotable"] == "0"
    e = [x for x in red.evidence([s], {}) if x["cell_id"] == "D001"][0]
    assert e["requires_peichen"] == 1
    assert e["firmness"] == "instrument_failure"


def test_incomplete_work_is_not_quotable(tmp_path):
    rows = []
    for b in range(5):
        for arm in ("idle_before", "work", "idle_after"):
            rows.append(row("D001", b, 0, arm, 15 if arm == "work" else 0,
                            ncomp=15))
    d = write_windows(tmp_path, rows)
    red.reduce_run(d)
    s = summary_rows(d)[0]
    assert s["quotable"] == "0"
    assert "G_N_CLASS" in s["gate_flags"]


@pytest.mark.parametrize("null_signal", [None, 16, 0])
def test_v2_requires_matching_null_control(tmp_path, null_signal):
    rows = []
    for b in range(5):
        for cell, signal in (("D001", 16), ("NULL_D001", null_signal)):
            if signal is None:
                continue
            for arm in ("idle_before", "work", "idle_after"):
                r = row(cell, b, 0, arm, signal if arm == "work" else 0)
                rows.append("2" + r[1:])
    d = write_windows(tmp_path, rows)
    red.reduce_run(d)
    s = [x for x in summary_rows(d) if x["cell_id"] == "D001"][0]
    assert s["quotable"] == ("1" if null_signal == 0 else "0")
    assert ("G_WINDOW_NULL" in s["gate_flags"]) == (null_signal != 0)
