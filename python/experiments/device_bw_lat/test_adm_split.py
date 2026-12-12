"""adm_split.py: the arithmetic behind the admission split, on synthetic rows.
No hardware.  Numbers here are made up to be easy to check by hand."""
import csv
import json
import math
import os
import sys

import pytest

# python/ is not a package (no __init__.py anywhere); every test under it puts
# its own directory on sys.path -- see latency_breakdown/test_analyze_bucket7.py.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adm_split as A  # noqa: E402

NS = 2.5  # ns per PLD cycle, 400 MHz


def _row(**kw):
    base = dict(row="d__s0dram", rep=0, cell=0, rate_mops_target="-1.000",
                valid=1, adm_identity_ok=1,
                p1_ar_valid=1000, p1_ar_stall=200, p1_ar_fire_bat=800,
                p1_ar_fire=800,
                bat_cycles=160000, p0_ar_valid=0, p0_ar_stall=0,
                lat_p50_ns=500.0, achieved_mops=0.0, rd_inflight_max=1,
                victim_hint="shared")
    base.update(kw)
    return {k: str(v) for k, v in base.items()}


def test_derive_arithmetic():
    d = A.derive(_row())
    # 200 stall cycles over 800 fires = 0.25 cycle/op = 0.625 ns
    assert d["adm_wait_ns"] == pytest.approx(200 / 800 * NS)
    # 160000 cycles over 800 fires = 200 cycles/op = 500 ns
    assert d["lat_bat_mean_ns"] == pytest.approx(500.0)
    assert d["post_adm_ns"] == pytest.approx(500.0 - 0.625)
    assert d["adm_share"] == pytest.approx(0.2)
    assert d["p0_ar_stall_share"] == 0.0          # no stream: 0/0 -> 0


def test_derive_drops_bad_rows():
    assert A.derive(_row(adm_identity_ok=0)) is None
    assert A.derive(_row(valid=0)) is None
    assert A.derive(_row(p1_ar_fire_bat=0)) is None


def _run_dir(tmp_path, name, hint, rows):
    d = tmp_path / name
    d.mkdir()
    (d / "manifest.json").write_text(json.dumps(
        {"argv": ["bin/device_bw_lat_probe", "--row", "d__s0dram",
                  "--hint", hint, "--victim-hint", rows[0]["victim_hint"]]}))
    with open(d / "result.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    return d


def test_reduce_run_groups_by_rate_and_tags_kind(tmp_path):
    rows = [_row(rep=r, rate_mops_target="-1.000") for r in range(3)]
    rows += [_row(rep=r, cell=1, rate_mops_target="0.000",
                  p1_ar_stall=400, p1_ar_valid=1200, bat_cycles=320000,
                  p0_ar_valid=100, p0_ar_stall=50) for r in range(3)]
    rows[1]["adm_identity_ok"] = "0"            # one bad rep at `off`
    d = _run_dir(tmp_path, "adm_shared_nc", "shared",
                 [dict(r, victim_hint="nc") for r in rows])
    cells = A.reduce_run(d)
    assert [c["rate_mops_target"] for c in cells] == [-1.0, 0.0]
    off, unp = cells
    assert off["n_valid"] == 2 and off["n_identity_bad"] == 1
    assert off["kind"] == "cross" and off["stream_hint"] == "shared"
    assert off["victim_hint"] == "nc"
    assert unp["adm_wait_ns_median"] == pytest.approx(400 / 800 * NS)
    assert unp["lat_bat_mean_ns_median"] == pytest.approx(1000.0)
    assert unp["p0_ar_stall_share_median"] == pytest.approx(0.5)
    # ds §5.2 G-A': clean fixture, no slot/frame sanity WARNs on either cell.
    assert off["warns"] == []
    assert unp["warns"] == []


def test_reduce_run_warns_off_cell_slot_when_stream_leaks(tmp_path):
    """ds §5.2 G-A': the `off` cell has no stream running, so p0_ar_valid
    must be 0 while the victim (p1_ar_valid) is firing.  A nonzero p0 means
    port 0's BSTAT slot leaked into the read -- or the wrong slot entirely."""
    rows = [_row(rep=r, rate_mops_target="-1.000", p0_ar_valid=100)
            for r in range(3)]
    rows += [_row(rep=r, cell=1, rate_mops_target="0.000",
                  p0_ar_valid=500, p1_ar_valid=1200, p1_ar_stall=400,
                  bat_cycles=320000) for r in range(3)]
    d = _run_dir(tmp_path, "adm_slot_leak", "shared", rows)
    cells = A.reduce_run(d)
    off, unp = cells
    assert len(off["warns"]) == 1
    assert "slot" in off["warns"][0]
    assert unp["warns"] == []


def test_reduce_run_warns_frame_when_fire_bat_short(tmp_path):
    """ds §5.2 G-A': p1_ar_fire_bat (whole batch) must be >= p1_ar_fire
    (kept-window increment) -- the batch total can only be shorter than the
    window it contains if the slot or the frame is wrong."""
    rows = [_row(rep=r, rate_mops_target="-1.000") for r in range(2)]
    rows += [_row(rep=r, cell=1, rate_mops_target="0.000",
                  p1_ar_fire_bat=700, p1_ar_fire=800,
                  p1_ar_valid=1200, p1_ar_stall=400, bat_cycles=320000)
             for r in range(2)]
    d = _run_dir(tmp_path, "adm_frame_short", "shared", rows)
    cells = A.reduce_run(d)
    off, unp = cells
    assert off["warns"] == []
    assert len(unp["warns"]) == 1
    assert "frame" in unp["warns"][0]


def test_reduce_run_warns_frame_ratio_on_off_cell(tmp_path):
    """ds §5.2 G-A': off cell, lat_bat_mean/lat_p50 outside [0.5, 2] means a
    BAT- or kept-window column was misread by an order of magnitude."""
    rows = [_row(rep=r, rate_mops_target="-1.000", bat_cycles=8_000_000,
                  lat_p50_ns=500.0) for r in range(2)]  # bat mean = 25000 ns
    rows += [_row(rep=r, cell=1, rate_mops_target="0.000") for r in range(2)]
    d = _run_dir(tmp_path, "adm_ratio_bad", "shared", rows)
    cells = A.reduce_run(d)
    off, unp = cells
    assert len(off["warns"]) == 1
    assert "frame" in off["warns"][0] and "lat_bat_mean" in off["warns"][0]
    assert unp["warns"] == []


def test_reduce_run_pre_schema_raises(tmp_path):
    """ds §5.2 G-A: a run taken before the 2026-08-21 probe has no
    adm_identity_ok column at all -- every row would otherwise silently
    count as identity-bad.  Refuse it instead."""
    d = tmp_path / "adm_preschema"
    d.mkdir()
    (d / "manifest.json").write_text(json.dumps(
        {"argv": ["bin/device_bw_lat_probe", "--row", "d__s0dram",
                  "--hint", "shared"]}))
    fieldnames = ["row", "rep", "cell", "rate_mops_target", "valid",
                  "lat_p50_ns"]
    with open(d / "result.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=fieldnames)
        w.writeheader()
        w.writerow({"row": "d__s0dram", "rep": 0, "cell": 0,
                    "rate_mops_target": "-1.000", "valid": 1,
                    "lat_p50_ns": 500.0})
    with pytest.raises(SystemExit, match="pre-admission-split"):
        A.reduce_run(d)


def test_reduce_run_prefers_manifest_hint(tmp_path):
    """the manifest's resolved `hint` key (ds §7) beats re-parsing argv --
    it is what the probe actually resolved `inherit`/defaults into."""
    rows = [_row(rep=r, rate_mops_target="-1.000", victim_hint="nc")
            for r in range(2)]
    d = tmp_path / "adm_manifest_hint"
    d.mkdir()
    (d / "manifest.json").write_text(json.dumps({
        "hint": "nc",
        "argv": ["bin/device_bw_lat_probe", "--row", "d__s0dram",
                 "--hint", "shared", "--victim-hint", "nc"]}))
    with open(d / "result.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    cells = A.reduce_run(d)
    assert cells[0]["stream_hint"] == "nc"
    assert cells[0]["kind"] == "same"


def test_reduce_run_tags_same_kind(tmp_path):
    rows = [_row(rep=r, rate_mops_target="-1.000", victim_hint="shared")
            for r in range(2)]
    d = _run_dir(tmp_path, "adm_shared_shared_same", "shared", rows)
    cells = A.reduce_run(d)
    assert cells[0]["kind"] == "same"


def _cell(rate, lat, adm, row="d__s0dram", s="shared", v="shared", n=3):
    return dict(row=row, stream_hint=s, victim_hint=v,
                kind="same" if s == v else "cross",
                rate_mops_target=rate, lat_bat_mean_ns_median=lat,
                adm_wait_ns_median=adm,
                post_adm_ns_median=lat - adm,
                n_valid=n)


@pytest.mark.parametrize("lat_unp,adm_unp,q1,q2", [
    (10000.0, 9000.0, "A", "dragged"),        # 90 % of the growth is at the door
    (10000.0, 100.0,  "B", "dragged"),        # accepted, then queued inside
    (10000.0, 5000.0, "C", "dragged"),
    (1050.0,  0.0,    "flat", "not_dragged"), # +5 %: nothing to split
    (1500.0,  400.0,  "A", "ambiguous"),      # 1.5x: growth 500, 80 % at door
])
def test_verdict_labels(lat_unp, adm_unp, q1, q2):
    cells = [_cell(-1.0, 1000.0, 0.0), _cell(0.0, lat_unp, adm_unp)]
    v = A.verdict(cells)
    assert len(v) == 1
    assert v[0]["q1_label"] == q1
    assert v[0]["q2_label"] == q2
    assert v[0]["delta_ns"] == pytest.approx(lat_unp - 1000.0)


def test_verdict_flags_self_contradicting_a():
    """ds §7: adm_wait cannot exceed the total growth -- if frac > 1.2 (or
    post_adm growth went negative) label A is self-contradictory, and
    verdict() must say so instead of quietly printing A."""
    cells = [_cell(-1.0, 1000.0, 0.0), _cell(0.0, 1500.0, 900.0)]  # frac=1.8
    v = A.verdict(cells)
    assert len(v) == 1
    assert v[0]["q1_label"] == "A"
    assert v[0]["flag"].startswith("FLAG")


def test_verdict_flags_duplicate_combo():
    """ds §7: the same (row, stream_hint, victim_hint, rate) cell appearing
    twice (e.g. two runs re-covering the same corner) must not be silently
    absorbed -- verdict() flags it, last one wins for the numbers."""
    cells = [_cell(-1.0, 1000.0, 0.0), _cell(-1.0, 1000.0, 0.0),
             _cell(0.0, 1050.0, 0.0)]
    v = A.verdict(cells)
    assert len(v) == 1
    assert "duplicate" in v[0]["flag"]


def test_verdict_one_line_per_combo():
    cells = [_cell(-1.0, 1000.0, 0.0), _cell(0.0, 9000.0, 100.0),
             _cell(-1.0, 400.0, 0.0, v="nc"), _cell(0.0, 420.0, 1.0, v="nc")]
    v = A.verdict(cells)
    assert {(x["stream_hint"], x["victim_hint"]) for x in v} == {
        ("shared", "shared"), ("shared", "nc")}


def test_verdict_no_data_when_a_side_has_zero_rows():
    cells = [_cell(-1.0, 1000.0, 0.0),
             _cell(0.0, float("nan"), float("nan"), n=0)]
    v = A.verdict(cells)
    assert len(v) == 1
    assert v[0]["q1_label"] == "no_data"
    assert v[0]["q2_label"] == "no_data"
    assert math.isnan(v[0]["drag_ratio"])


def test_cli_writes_csv_and_md(tmp_path):
    rows = [_row(rep=r) for r in range(2)] + [
        _row(rep=r, cell=1, rate_mops_target="0.000",
             bat_cycles=8_000_000, p1_ar_stall=600_000) for r in range(2)]
    d = _run_dir(tmp_path, "adm_shared_shared", "shared", rows)
    out = tmp_path / "sum"
    A.main([str(d), "--out", str(out)])
    got = list(csv.DictReader(open(out / "adm_split.csv")))
    assert len(got) == 2
    assert set(A.SUMMARY_COLS) == set(got[0].keys())
    md = (out / "adm_verdict.md").read_text()
    assert "d__s0dram" in md and "shared / shared" in md


def test_cli_md_has_warnings_heading(tmp_path):
    """ds §7: the WARN/FLAG lines are collected under one ### Warnings
    heading after the table, even when there happen to be none."""
    rows = [_row(rep=r) for r in range(2)] + [
        _row(rep=r, cell=1, rate_mops_target="0.000",
             bat_cycles=8_000_000, p1_ar_stall=600_000) for r in range(2)]
    d = _run_dir(tmp_path, "adm_shared_shared_warn", "shared", rows)
    out = tmp_path / "sum_warn"
    A.main([str(d), "--out", str(out)])
    md = (out / "adm_verdict.md").read_text()
    assert "### Warnings" in md


def test_cli_all_dropped_group_is_labelled_no_data(tmp_path):
    rows = [_row(rep=r) for r in range(2)] + [
        _row(rep=r, cell=1, rate_mops_target="0.000", adm_identity_ok=0)
        for r in range(2)]
    d = _run_dir(tmp_path, "adm_shared_shared_bad", "shared", rows)
    out = tmp_path / "sum3"
    A.main([str(d), "--out", str(out)])
    got = list(csv.DictReader(open(out / "adm_split.csv")))
    unp = [r for r in got if r["rate_mops_target"] == "0.0"][0]
    assert unp["n_valid"] == "0"
    assert unp["n_identity_bad"] == "2"
    md = (out / "adm_verdict.md").read_text()
    assert "no_data" in md
