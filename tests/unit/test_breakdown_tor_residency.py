"""breakdown_tor_residency: reducer + driver tests, synthetic data only.

Design: doc/specs/2026-09-03-breakdown-tor-residency-ds.zh.md.
Run by `make check` via `PYTHONPATH=python python3 -m pytest tests/unit -q`.
No root, no rig, no MSR, no matplotlib (tests/unit/README.md).
"""
import csv, importlib.util, json, pathlib, textwrap

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
PKG = REPO / "python/experiments/breakdown_tor_residency"


def _load(name):
    spec = importlib.util.spec_from_file_location(name, PKG / f"{name}.py")
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


red = _load("reduce_v1")


# ── a result.rpt fixture: one Path-4 host read, the nested pair ─────────────
# Numbers chosen so Little's law lands on round values at 2.3 GHz:
#   IA   @S1: 391.0 / 1.00 / 2.3 = 170.0 ns   (the requester's entry)
#   RRQ  @S0: 230.0 / 1.00 / 2.3 = 100.0 ns   (the far home's entry)
# Nested (170 >= 100), inserts 1.00 on both -> both halves quotable.
RPT_P4 = textwrap.dedent("""\
    ==== cacheline_state_latency ====
    case: S0.S0_I.S1_R
    home=S0(node0) start=I@S0(cpu2) op=R@S1(cpu36)
    tests=16 iters=64 seed=0 pmon_reps=30 pmon_raw=0 pmon_idle=spin cha_pin=15 tsc_per_ns=2.0000 sweep=scan
    timed: samples=1024 median_ns=178.0 min_ns=150 max_ns=980
    timed_hot_floor: samples=1024 median_ns=22 min_ns=20 max_ns=24

    ==== single-CHA noise check (all-CHA sum vs single hottest CHA vs calibrated fixed home CHA; mean s=stddev[min,max] over 30 reps) ====
      calibrated home CHA index [PA-hash(hammer)]: C15  (home socket S0; read on BOTH sockets; calib cols = 10%-trimmed mean[p10,p90] over 30 reps; per-op = (N-summed)/N)
      cha-bucket: N=16 lines on the home CHA per window
      bucket_pa[00] = 0x00012340c000
      bucket_pa[01] = 0x00012340d000
      bucket_pa[02] = 0x00012340e000
      bucket_pa[03] = 0x00012340f000
      bucket_pa[04] = 0x000123410000
      bucket_pa[05] = 0x000123411000
      bucket_pa[06] = 0x000123412000
      bucket_pa[07] = 0x000123413000
      bucket_pa[08] = 0x000123414000
      bucket_pa[09] = 0x000123415000
      bucket_pa[10] = 0x000123416000
      bucket_pa[11] = 0x000123417000
      bucket_pa[12] = 0x000123418000
      bucket_pa[13] = 0x000123419000
      bucket_pa[14] = 0x00012341a000
      bucket_pa[15] = 0x00012341b000
      figure                 sum_all_CHA(both)          top1_CHA(per-rep max)        calib_S0(idx)            calib_S1(idx)            ratio_top1  ratio_calib
      tor_occ_ia_any         9000.0 s10.00[8000,9900]   S1C15 8000.0 s10.00[7000,8900] C15 0.00 s0.00[0.00,0.00] C15 391.00 s10.00[380.00,400.00] 1.00        1.00
      tor_ins_ia_any         20.0 s1.00[18,22]          S1C15 16.0 s0.00[16,16]       C15 0.00 s0.00[0.00,0.00] C15 1.00 s0.00[1.00,1.00] 1.00        1.00
      tor_occ_rrq_any        4000.0 s10.00[3000,4900]   S0C15 3600.0 s10.00[3000,3900] C15 230.00 s5.00[220.00,240.00] C15 0.00 s0.00[0.00,0.00] 1.00        1.00
      tor_ins_rrq_any        18.0 s1.00[16,20]          S0C15 16.0 s0.00[16,16]       C15 1.00 s0.00[1.00,1.00] C15 0.00 s0.00[0.00,0.00] 1.00        1.00
      tor_occ_drd            8900.0 s10.00[8000,9900]   S1C15 7900.0 s10.00[7000,8900] C15 0.00 s0.00[0.00,0.00] C15 389.00 s10.00[380.00,400.00] 1.00        1.00
      tor_ins_drd            20.0 s1.00[18,22]          S1C15 16.0 s0.00[16,16]       C15 0.00 s0.00[0.00,0.00] C15 1.00 s0.00[1.00,1.00] 1.00        1.00
      prq0_rej               0.0 s0.00[0,0]             S0C-1 0.0 s0.00[0,0]          C15 0.00 s0.00[0.00,0.00] C15 0.00 s0.00[0.00,0.00] 1.00        1.00
      prq1_rej               0.0 s0.00[0,0]             S0C-1 0.0 s0.00[0,0]          C15 0.00 s0.00[0.00,0.00] C15 0.00 s0.00[0.00,0.00] 1.00        1.00
      rxc_ins_prqrej         0.0 s0.00[0,0]             S0C-1 0.0 s0.00[0,0]          C15 0.00 s0.00[0.00,0.00] C15 0.00 s0.00[0.00,0.00] 1.00        1.00
    DONE
    """)

LAT_P4 = "\n".join(
    ["case,home,start_node,start_state,op_node,op,test_idx,line_idx,pa,cpu,"
     "timing_source,latency_ticks,latency_ns,value_observed,status,hot_ns"]
    + [f"S0.S0_I.S1_R,S0,S0,I,S1,R,0,{i},0x0,36,tsc,0,{150+i},0x0,ok,22" for i in range(57)]) + "\n"


def _make_run(tmp_path, rpt=RPT_P4, lat=LAT_P4, uncore="0x1717", asf="0x817", restored=None):
    tmp_path.mkdir(parents=True, exist_ok=True)
    run = tmp_path / "20260903_1900"
    cell = [22, "path2/breakdown", "InterC", 4, "S0", "S0", "I", "S1", "R", None, "dram", "host read"]
    (run / "raw/S0.S0_I.S1_R/r1").mkdir(parents=True)
    (run / "raw/S0.S0_I.S1_R/r1/result.rpt").write_text(rpt)
    (run / "raw/S0.S0_I.S1_R/r1/latencies.csv").write_text(lat)
    (run / "manifest.json").write_text(json.dumps({
        "run_id": "20260903_1900", "cha_pin": 15, "cha_bucket": 16, "cells": [cell],
        "uncore_0x620": {"as_found": {"2": asf, "34": asf},
                         "pinned": {"2": uncore, "34": uncore},
                         "restored": {"2": restored or asf, "34": restored or asf}}}))
    return run


def test_littles_law_and_the_nested_pair(tmp_path):
    rows = red.reduce(_make_run(tmp_path), repo=REPO)   # repo=tmp -> no figure CSVs
    assert len(rows) == 1
    r = rows[0]
    assert r["uncore_ghz"] == pytest.approx(2.3)
    assert r["class_req"] == "IA" and r["socket_req"] == "S1"
    assert r["R_req_ns"] == pytest.approx(170.0, abs=0.1)
    assert r["class_home"] == "RRQ" and r["socket_home"] == "S0"
    assert r["R_home_ns"] == pytest.approx(100.0, abs=0.1)
    assert r["gate_nested"] is True          # ds §5 G7: requester entry outlives the home's
    assert r["R_drd_ns"] == pytest.approx(389.0 / 2.3, abs=0.1)   # the G6 demand-class twin


def test_gates_and_quotable(tmp_path):
    """With no figure reference, G4 cannot pass -- so the residency is
    INSTRUMENT-ok but not quotable.  A gate that cannot see its reference must
    fail, never pass silently."""
    r = red.reduce(_make_run(tmp_path), repo=REPO)[0]
    assert r["gate_ins_req"] is True and r["gate_ins_home"] is True
    assert r["gate_cha"] is True and r["gate_clock"] is True
    assert r["gate_hot_floor"] is True       # 22 ns, the core held its clock
    assert r["gate_reject"] is None          # a host bar has no PRQ reject gate
    # the fixture's e2e (178 ns) is the InterC bar's own measured_full, so G4
    # passes and the residency is fully quotable -- the end-to-end path.
    assert r["e2e_ref_ns"] == pytest.approx(178.0)
    assert r["gate_latency"] is True
    assert r["instrument_ok_req"] and r["instrument_ok_home"]
    assert r["quotable_req"] and r["quotable_home"]


def test_a_downclocked_rep_voids_e2e_and_not_the_residency(tmp_path):
    """ds §10.9: a 44 ns hot floor means the core downclocked.  That rep's e2e
    is void; R is uncore-timed and survives.  The two were one gate until
    2026-09-03, which would have thrown away the run's whole point."""
    lat = LAT_P4.replace(",ok,22", ",ok,44")
    r = red.reduce(_make_run(tmp_path, lat=lat), repo=REPO)[0]
    assert r["hot_floor_ns"] == pytest.approx(44.0)
    assert r["gate_hot_floor"] is False and r["gate_latency"] is False
    assert r["gate_clock"] is True           # the UNCORE pin is untouched
    assert r["instrument_ok_req"]            # ... so the residency still stands
    assert not r["quotable_req"]             # ... but e2e is void, so not quotable
    assert r["R_req_ns"] == pytest.approx(170.0, abs=0.1)


def test_a_missing_figure_reference_table_is_an_error(tmp_path):
    """A reducer that cannot find the figures must not mark every bar quotable."""
    with pytest.raises(FileNotFoundError):
        red.figure_e2e(REPO / "does" / "not" / "exist")


def test_e2e_percentiles_come_from_latencies_csv(tmp_path):
    r = red.reduce(_make_run(tmp_path), repo=REPO)[0]
    assert r["e2e_median_ns"] == pytest.approx(178.0)   # 150..206, median 178
    assert r["e2e_p25_ns"] == pytest.approx(164.0)
    assert r["e2e_p75_ns"] == pytest.approx(192.0)
    assert r["hot_floor_ns"] == pytest.approx(22.0)


def test_a_zero_insert_class_is_a_result_not_a_crash(tmp_path):
    """The diagonal Path-1 corners read 0 inserts in the bucket replay (ds §6
    E9).  That must reduce to R = empty and quotable = 0, never an exception."""
    rpt = RPT_P4.replace("C15 1.00 s0.00[1.00,1.00] C15 0.00 s0.00[0.00,0.00] 1.00        1.00",
                         "C15 0.00 s0.00[0.00,0.00] C15 0.00 s0.00[0.00,0.00] 1.00        1.00")
    r = red.reduce(_make_run(tmp_path, rpt=rpt), repo=REPO)[0]
    assert r["R_home_ns"] is None
    assert r["gate_ins_home"] is False and not r["quotable_home"]
    assert r["instrument_ok_req"]         # the requester half is untouched


def test_an_unpinned_uncore_fails_the_clock_gate(tmp_path):
    """min != max in MSR 0x620 means the ns are not convertible (ds §10.7)."""
    r = red.reduce(_make_run(tmp_path, uncore="0x817"), repo=REPO)[0]
    assert r["gate_clock"] is False
    assert not r["instrument_ok_req"] and not r["instrument_ok_home"]
    assert not r["quotable_req"]


def test_an_unrestored_uncore_fails_the_clock_gate(tmp_path):
    r = red.reduce(_make_run(tmp_path, restored="0x1717"), repo=REPO)[0]
    assert r["gate_clock"] is False


def test_a_device_read_cells_rows_are_not_dropped(tmp_path):
    """host_arm.c stamps a device READ's rows status="dev"; filtering on "ok"
    alone emptied the percentiles on eight bars while the device writes beside
    them kept theirs."""
    lat = LAT_P4.replace(",tsc,", ",fpga,").replace(",ok,22", ",dev,0")
    med, p25, p75, hot, n = red.parse_latencies(_write_lat(tmp_path, lat))
    assert n == 57 and p25 is not None and p75 is not None
    assert hot is None                    # a device cell has no hot floor


def _write_lat(tmp_path, text):
    p = tmp_path / "latencies.csv"; p.write_text(text); return p


def test_the_summary_applies_the_same_vetoes_as_the_per_rep_rows(tmp_path):
    """summary.csv is what freeze_tor_residency.py publishes as the ds §5
    verdict, so a gate that passes there but fails per rep reaches the figure.
    Two paths used to do exactly that: a bar absent from the figure CSVs, and a
    bar every rep of which downclocked."""
    import csv as _csv
    # (a) a bar name no figure draws -> G4 has nothing to check -> NOT a pass
    run = _make_run(tmp_path)
    man = json.loads((run / "manifest.json").read_text())
    man["cells"][0][2] = "NoSuchBar"
    (run / "manifest.json").write_text(json.dumps(man))
    red.reduce(run, repo=REPO)
    row = next(_csv.DictReader(open(run / "summary.csv")))
    assert row["gate_latency"] == "0" and row["quotable_req"] == "0"
    assert row["quotable_home"] == "0"

    # (b) every rep downclocked -> e2e void -> G4 void, residency untouched
    run2 = _make_run(tmp_path / "b", lat=LAT_P4.replace(",ok,22", ",ok,44"))
    red.reduce(run2, repo=REPO)
    row2 = next(_csv.DictReader(open(run2 / "summary.csv")))
    assert row2["gate_hot_floor"] == "0" and row2["gate_latency"] == "0"
    assert row2["quotable_req"] == "0"
    assert row2["instrument_ok_req"] == "1"      # R is uncore-timed, it stands


def test_a_twin_is_never_quotable(tmp_path):
    """ds §2: a differential twin records e2e and never reaches a bracket."""
    import csv as _csv
    run = _make_run(tmp_path)
    man = json.loads((run / "manifest.json").read_text())
    man["cells"][0][1] = ""                      # no figure -> a twin
    (run / "manifest.json").write_text(json.dumps(man))
    red.reduce(run, repo=REPO)
    row = next(_csv.DictReader(open(run / "summary.csv")))
    assert row["instrument_ok_req"] == "0" and row["quotable_req"] == "0"
    assert "differential twin" in row["notes"]


def test_result_csv_schema_is_frozen(tmp_path):
    """ds §7. A column added on one side only shifts every later field."""
    run = _make_run(tmp_path)
    red.reduce(run, repo=REPO)
    with open(run / "result.csv", newline="") as fh:
        assert next(csv.reader(fh)) == red.FIELDS
    assert red.FIELDS[:9] == ["corner", "figure", "bar", "path", "requester",
                              "opcode", "holder", "home", "rep"]
    for k in ("R_req_ns", "R_home_ns", "quotable_req", "quotable_home",
              "instrument_ok_req", "gate_hot_floor", "gate_consistency"):
        assert k in red.FIELDS


# ── the driver's cell table ─────────────────────────────────────────────────
run = _load("run_v1")


def test_every_cell_has_a_unique_corner():
    corners = [run.corner_of(c) for c in run.CELLS]
    assert len(corners) == len(set(corners)) == 35
    assert set(run.parse_args(["--dry-run"]).cells) == set(range(1, 32))
    extension = [c for c in run.CELLS if c[0] > 31]
    assert {c[3] for c in extension} == {1, 2, 3, 4}
    assert all(c[2].endswith(" RdCurr") and c[7:10] == ("CXL", "R", "nc")
               for c in extension)


def test_the_matrix_covers_every_drawn_bar_of_both_figures():
    """The original 28 bars plus one RdCurr bar for each path. the ds §4.1 24 plus the four CXL_R-owned ones,
    which cost three more cells and leave no bar without a bracket.

    The relation is COVERAGE, not equality (2026-09-03).  The matrix is a
    measurement campaign and the figures are a drawing decision: on that date
    the author dropped the two `RdOwnNoData` bars (it is an `RdOwn` whose
    response carries no data) and stopped decomposing the two `WOWrInvF`
    bars, so each figure draws six bars per path instead of seven.  The
    campaign still measures all 28 -- re-running it is expensive and the rows
    are the record -- so what this test defends is that no DRAWN bar is
    missing a bracket, never that nothing extra was measured.

    A DRAWN BAR MAY GET ITS BRACKET FROM ELSEWHERE (2026-09-04).  The two
    host non-temporal write bars are not in this campaign and never will be:
    the sweep this campaign replays has no non-temporal op in its vocabulary
    (`op_e` in include/coherence/corner.h), so they come from
    `host_bw_lat_probe --victim-op nt` and carry their own residency in
    `doc/writing/plots/path2/breakdown/data/nt_bars.csv`.  They are exempted
    HERE and checked THERE, so the rule the test states stays true: every
    drawn bar has a measured TOR residency behind it.
    """
    got = {(c[1], c[2]) for c in run.CELLS if c[1]}
    assert len(got) == 32
    nt = REPO / "doc/writing/plots/path2/breakdown/data/nt_bars.csv"
    elsewhere = set()
    if nt.exists():
        with open(nt, newline="") as fh:
            for r in csv.DictReader(fh):
                assert r["tor_res_ns"], f"{r['bar']}: no residency of its own"
                elsewhere.add(r["bar"])
    for fig, csvp, in (("path1/breakdown", "doc/writing/plots/path1/breakdown/data/path1_segments.csv"),
                       ("path2/breakdown", "doc/writing/plots/path2/breakdown/data/segments_drawn.csv")):
        p = REPO / csvp
        with open(p, newline="") as fh:
            drawn = {r["bar"] for r in csv.DictReader(fh)}
        assert drawn <= {b for f, b in got if f == fig} | elsewhere, fig


def test_the_op_core_is_never_the_keeper_and_never_a_package_first_cpu():
    a = run.parse_args(["--dry-run"])
    assert a.cpu_s0 not in (0, 32) and a.cpu_s1 not in (0, 32)
    assert a.op_cpu_s0 not in (0, 32) and a.op_cpu_s1 not in (0, 32)
    assert a.op_cpu_s1 != a.cpu_s1 and a.op_cpu_s0 != a.cpu_s0
    with pytest.raises(SystemExit):
        run.parse_args(["--dry-run", "--op-cpu-s1", "34"])
    with pytest.raises(SystemExit):
        run.parse_args(["--dry-run", "--cpu-s1", "32"])


def test_the_argv_carries_the_pin_the_bucket_and_the_right_hint():
    a = run.parse_args(["--dry-run"])
    for c in run.CELLS:
        cmd = " ".join(run.binary_cmd(a, c, pathlib.Path("/tmp/x")))
        assert "--pmon-cha-calib --cha-pin 15 --cha-bucket 16" in cmd
        assert "--prefetch off" in cmd and "--freq-pin on" in cmd
        if c[7] == "CXL":
            flag = "--dev-rd-hint" if c[8] == "R" else "--dev-wr-hint"
            assert f"{flag} {c[9]}" in cmd
            assert "--op-cpu" not in cmd
        else:
            assert "--op-cpu 36" in cmd            # every host bar's op is on S1
        if c[6] == "M":
            assert "--m-construct dram" in cmd


def test_the_rep_order_is_seeded_and_reproducible():
    a = run.parse_args(["--dry-run"])
    o1 = [run.cell_key(c) for c in run.order_for_rep(run.CELLS, 1, a.seed)]
    o2 = [run.cell_key(c) for c in run.order_for_rep(run.CELLS, 1, a.seed)]
    o3 = [run.cell_key(c) for c in run.order_for_rep(run.CELLS, 2, a.seed)]
    assert o1 == o2 and o1 != o3
    assert sorted(o1) == sorted(run.cell_key(c) for c in run.CELLS)
