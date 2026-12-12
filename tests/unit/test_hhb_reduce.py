"""The HDM breakdown refresh reducer's rules, on synthetic windows.

Each test is one way the reduction could quietly say something the measurement
does not support:

  * a negative net is a real observation (a broken background model or a
    leaking window) and must survive to the CSV, not be clamped to 0;
  * an unavailable counter is not a 0 -- the pair leaves the estimate;
  * a residency needs a DENOMINATOR, not a positive number: a class that only
    saw background nets a few counts over hundreds of operations, and
    occupancy over that is noise over noise;
  * the matched null gates a claim of ABSENCE at +/-epsilon, and gates a
    DETECTION by separation -- demanding a +/-0.1 null before believing a
    +24-per-request signal would refuse a result for an unrelated reason;
  * a run with no pinned mesh clock has no residency at all.
"""
import csv
import importlib.util
import json
import pathlib

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
MOD = REPO / "python/experiments/hdm_host_bias_breakdown_refresh/reduce.py"

HEADER = ("schema_version,run_id,cell_id,case,pool_id,block,pair,arm,segment,"
          "pass,socket,cha,pmu,box,event,event_code,umask,filter,unit,raw_count,"
          "open_before_ns,open_after_ns,close_before_ns,close_after_ns,"
          "time_enabled,time_running,read_ok,n_completed,n_planned,window_ns,"
          "gate_flags")


def _load():
    spec = importlib.util.spec_from_file_location("hhb_reduce", MOD)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def _row(cell, event, arm, block, pair, raw, *, pas="tor_prq", sock="S1",
         cha="14", n=16, win=100000, read_ok=1, gates="ok"):
    return (f"1,run,{cell},HDM.S0_M.CXL_W-nc_push,pool,{block},{pair},{arm},op,"
            f"{pas},{sock},{cha},cha,pool,{event},0x35,0x20,0x0,count,{raw},"
            f"0,0,0,0,0,0,{read_ok},{n if arm == 'work' else 0},16,{win},{gates}")


def _write(tmp_path, rows, matrix=True, pinned=0x1717):
    (tmp_path / "windows.csv").write_text(HEADER + "\n" + "\n".join(rows) + "\n")
    if matrix:
        (tmp_path / "matrix.csv").write_text(
            "schema_version,cell_id,case,role,home,bias,holder_socket,"
            "holder_state,op,hint,write_mode,rsf_history,plotted\n"
            "1,H023,HDM.S0_M.CXL_W-nc_push,demand,HDM,host,RS,M,ItoMWr,0x2,"
            "plain,held,1\n")
    man = {"uncore_0x620_pinned_s1": pinned} if pinned else {}
    (tmp_path / "manifest.json").write_text(json.dumps(man))
    return tmp_path


def _summary(tmp_path):
    with (tmp_path / "summary.csv").open(newline="") as f:
        return list(csv.DictReader(f))


def _pairs(cell, event, values, **kw):
    """One block per (block, pair) triple: work/idle_before/idle_after."""
    out = []
    for block, (w, i0, i1) in enumerate(values):
        out.append(_row(cell, event, "work", block, 0, w, **kw))
        out.append(_row(cell, event, "idle_before", block, 0, i0, **kw))
        out.append(_row(cell, event, "idle_after", block, 0, i1, **kw))
    return out


def test_negative_net_survives(tmp_path):
    m = _load()
    # work reads LESS than the background: a real, signed observation.
    rows = _pairs("H023", "tor_ins_prq", [(10, 40, 40)] * 5)
    m.reduce_run(_write(tmp_path, rows))
    r = [x for x in _summary(tmp_path) if x["metric"] == "cha.tor_ins_prq"][0]
    assert float(r["estimate"]) < 0, r
    assert r["status"] in ("invalid", "unresolved", "bounded")


def test_unavailable_counter_is_not_a_zero(tmp_path):
    m = _load()
    rows = _pairs("H023", "tor_ins_prq", [(32, 16, 16)] * 5)
    # one pair's work arm could not be read: raw empty AND read_ok 0
    rows.append(_row("H023", "tor_ins_prq", "work", 5, 0, "", read_ok=0))
    rows.append(_row("H023", "tor_ins_prq", "idle_before", 5, 0, 16))
    rows.append(_row("H023", "tor_ins_prq", "idle_after", 5, 0, 16))
    m.reduce_run(_write(tmp_path, rows))
    r = [x for x in _summary(tmp_path) if x["metric"] == "cha.tor_ins_prq"][0]
    # five clean blocks, one dropped: the estimate is the clean ones' and the
    # drop is recorded as a counter gate, never averaged in as 0.
    assert r["n_blocks"] == "5", r
    assert "G_COUNTER" in r["gate_flags"]


def test_residency_needs_a_real_denominator(tmp_path):
    m = _load()
    rows = []
    # occupancy has a big net; inserts net only ~0.05 per completed op.
    rows += _pairs("H023", "tor_occ_prq", [(9000, 100, 100)] * 5)
    rows += _pairs("H023", "tor_ins_prq", [(17, 16, 16)] * 5)
    m.reduce_run(_write(tmp_path, rows))
    r = [x for x in _summary(tmp_path) if x["metric"] == "R_req_PRQ"][0]
    assert r["status"] == "unavailable", r
    assert r["estimate"] == ""
    assert "G_CLASS" in r["gate_flags"]


def test_residency_uses_the_pinned_clock(tmp_path):
    m = _load()
    rows = []
    rows += _pairs("H023", "tor_occ_prq", [(2300 + 100, 100, 100)] * 5)
    rows += _pairs("H023", "tor_ins_prq", [(16 + 16, 16, 16)] * 5)
    m.reduce_run(_write(tmp_path, rows))
    r = [x for x in _summary(tmp_path) if x["metric"] == "R_req_PRQ"][0]
    # 2300 cycles over 16 inserts at 2.3 GHz = 62.5 ns
    assert abs(float(r["estimate"]) - 62.5) < 0.1, r
    assert r["unit"] == "ns"


def test_no_pinned_clock_means_no_residency(tmp_path):
    m = _load()
    rows = []
    rows += _pairs("H023", "tor_occ_prq", [(2400, 100, 100)] * 5)
    rows += _pairs("H023", "tor_ins_prq", [(32, 16, 16)] * 5)
    m.reduce_run(_write(tmp_path, rows, pinned=0))
    r = [x for x in _summary(tmp_path) if x["metric"] == "R_req_PRQ"][0]
    assert r["status"] == "unavailable"
    assert "G_CLOCK" in r["gate_flags"]


def test_null_gates_absence_but_not_detection():
    m = _load()
    bounded = dict(status="bounded", estimate="0.01", ci95_lo="-0.02",
                   ci95_hi="0.04", quotable="1")
    noisy_null = dict(status="unresolved", estimate="0.3", ci95_lo="-2.0",
                      ci95_hi="2.6", quotable="0")
    claim_absence = dict(status="bounded", estimate="0.0", ci95_lo="-0.05",
                         ci95_hi="0.05", quotable="1")
    detection = dict(status="detected", estimate="24.2", ci95_lo="23.0",
                     ci95_hi="25.4", quotable="1")
    # an absence claim needs a null that is itself bounded
    assert m._null_ok(claim_absence, bounded)
    assert not m._null_ok(claim_absence, noisy_null)
    # a detection needs SEPARATION from the null, not a +/-0.1 null
    assert m._null_ok(detection, noisy_null)
    near = dict(status="unresolved", estimate="20.0", ci95_lo="10.0",
                ci95_hi="30.0", quotable="0")
    assert not m._null_ok(detection, near)


def test_matched_null_failure_propagates(tmp_path):
    m = _load()
    rows = []
    rows += _pairs("H023", "tor_ins_prq", [(32, 16, 16)] * 5)
    # the cell's own null also sees the signal: the window is not clean.
    rows += _pairs("NULL_H023", "tor_ins_prq", [(32, 16, 16)] * 5)
    m.reduce_run(_write(tmp_path, rows))
    r = [x for x in _summary(tmp_path)
         if x["metric"] == "cha.tor_ins_prq" and x["cell_id"] == "H023"][0]
    assert r["quotable"] == "0"
    assert "G_NULL" in r["gate_flags"]


def test_coverage_has_a_row_per_bar_and_metric(tmp_path):
    m = _load()
    rows = _pairs("H023", "tor_ins_prq", [(32, 16, 16)] * 5)
    _, cov = m.reduce_run(_write(tmp_path, rows))
    assert len(cov) == len(m.PLOTTED) * len(m.REQUIRED)
    assert all(c["reason"] for c in cov)
    # a corner with no RS holder cannot have a remote snoop entry
    na = [c for c in cov if c["case"] == "HDM.S0_I.CXL_R-nc"
          and c["metric"] == "R_snp_IPQ"]
    assert na and na[0]["status"] == "not_applicable"
