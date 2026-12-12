"""
test_reduce_cha_imc_bottleneck -- pin the legacy reducer to gd_plan.h and to the
pre-registered rules of doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md.

Everything here is SYNTHETIC: rows are built from the frozen schema-2 header,
and the only filesystem use is pytest's tmp_path for the two tests that must
go through a real run directory.

THE FIRST TEST IS THE IMPORTANT ONE.  reduce_cha_imc_bottleneck.py carries an embedded
copy of GD_CSV_HEADER and of the gate-bit table; a column added to gd_plan.h
and not here would make the reducer read a value by the wrong name and every
number downstream would still look plausible.  So the drift is a test failure,
not a runtime surprise on a run that already cost rig time.
"""
import json
import os
import sys

import pytest

# python/ is not a package (no __init__.py anywhere); every test under it puts
# its own directory on sys.path -- see device_bw_lat/test_adm_split.py.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import reduce_cha_imc_bottleneck as R  # noqa: E402


# ---------------------------------------------------------------------------
# the C header, bit for bit
# ---------------------------------------------------------------------------
def test_gd_plan_h_is_findable():
    assert os.path.exists(R.GD_PLAN_H), (
        "gd_plan.h moved; the drift check below silently becomes a no-op")


def test_csv_header_matches_the_c_header():
    c = R.c_header_from_file()
    assert c is not None, "could not extract GD_CSV_HEADER from gd_plan.h"
    assert c == R.GD_CSV_HEADER, (
        "GD_CSV_HEADER in gd_plan.h and in reduce_cha_imc_bottleneck.py have DRIFTED. "
        "The schema is frozen (ds section 7.1): a new column is a "
        "GD_SCHEMA_VERSION bump, and both copies move together.")


def test_csv_header_column_count():
    assert len(R.GD_CSV_HEADER.split(",")) == R.GD_CSV_NCOL


def test_gate_table_matches_the_c_gate_bits():
    c = R.c_gate_bits_from_file()
    assert c is not None
    assert c == R.GATE_BIT, (
        "the GATES table drifted from gd_plan.h; symmetric difference: %s"
        % sorted(set(c.items()) ^ set(R.GATE_BIT.items())))


def test_unknown_bit_prints_rather_than_vanishing():
    names = R.gate_names(R.GATE_BIT["G_RATE"] | 0x8000)
    assert "G_RATE" in names
    assert any(n.startswith("bit 0x") for n in names)


# ---------------------------------------------------------------------------
# synthetic rows on the frozen schema
# ---------------------------------------------------------------------------
COLS = R.GD_CSV_HEADER.split(",")

BASE = {
    "schema_version": "2", "run_id": "t", "git_sha": "", "host_id": "h",
    "boot_id": "b", "logical_cell_id": "SS.0.5.rep0", "pass_id": "base",
    "cell_seq": "0", "rep": "0", "order_idx": "0", "mapping_epoch": "e",
    "map_sha": "s", "imc_model_id": "0x1", "home_socket": "0",
    "requester_socket": "1", "probe_cpu": "36", "loc_rel": "SS",
    "cha_mode": "single", "cha_x": "15", "pressure_cha_id": "15",
    "cha_weight_id": "0", "imc_box_m": "2", "pressure_imc_box": "2",
    "pool_window_set_id": "1", "probe_pool_id": "1", "pressure_pool_id": "2",
    "pressure_target_frac": "0.5", "pressure_target_gbps": "4",
    "pressure_target_mops": "62.5", "pressure_completed_ops": "1000",
    "pressure_achieved_mops": "62", "pressure_lookup_per_op": "1",
    "pressure_hit_per_op": "0.01", "pressure_dir_per_op": "0.95",
    "pressure_gdir_mops": "59", "pressure_dram_gbps": "4.0",
    "probe_samples": "256", "probe_completed_ops": "4096",
    "solo_before_p50_ns": "100", "solo_after_p50_ns": "100",
    "matched_solo_p50_ns": "100", "loaded_p25_ns": "105",
    "loaded_p50_ns": "112", "loaded_p75_ns": "130", "loaded_p95_ns": "180",
    "loaded_p99_ns": "220", "delta_p50_ns": "12",
    "cha_tor_inserts": "", "cha_tor_occupancy": "", "cha_ingress_inserts": "",
    "cha_ingress_rejects": "", "m2m_dir_lookup": "1000",
    "m2m_imc_reads": "1000", "imc_cas_rd": "1000", "imc_cas_wr": "10",
    "imc_rpq_inserts": "1000", "imc_rpq_occupancy": "",
    "probe_core_khz": "3000000", "pf_0x1a4": "47", "gate_flags": "0",
}


def row(**kw):
    r = dict(BASE)
    r.update({k: str(v) for k, v in kw.items()})
    assert set(r) == set(COLS), sorted(set(r) ^ set(COLS))
    return r


MANIFEST = {
    "rungs": "parked,0.125,0.25,0.5,0.75,0.9,1.0,unpaced",
    "required_pass_set": "base",
    "ceiling_gbps_SS": 8.0, "ceiling_gbps_SD": 10.0,
    "ceiling_gbps_DS": 12.0, "ceiling_gbps_DD": 12.0,
}


def write_run(tmp_path, rows, manifest=None, header=None):
    d = tmp_path / "run_20260827_0000"
    d.mkdir()
    hdr = header if header is not None else R.GD_CSV_HEADER
    with open(d / "result.csv", "w") as fh:
        fh.write(hdr + "\n")
        for r in rows:
            fh.write(",".join(r.get(c, "") for c in hdr.split(",")) + "\n")
    with open(d / "manifest.json", "w") as fh:
        json.dump(MANIFEST if manifest is None else manifest, fh)
    return str(d)


# ---------------------------------------------------------------------------
# loading refuses what it cannot read
# ---------------------------------------------------------------------------
def test_refuses_a_wrong_schema_version(tmp_path):
    d = write_run(tmp_path, [row(schema_version=1)])
    with pytest.raises(R.Refused) as e:
        R.load_run(d)
    assert "schema_version" in str(e.value)


def test_refuses_a_drifted_header(tmp_path):
    bad = R.GD_CSV_HEADER.replace("delta_p50_ns", "delta_ns")
    d = write_run(tmp_path, [row()], header=bad)
    with pytest.raises(R.Refused) as e:
        R.load_run(d)
    assert "frozen schema" in str(e.value)


def test_loads_a_clean_run(tmp_path):
    d = write_run(tmp_path, [row()])
    rows, man, hdr = R.load_run(d)
    assert len(rows) == 1 and hdr == R.GD_CSV_HEADER
    assert man["ceiling_gbps_SS"] == 8.0


# ---------------------------------------------------------------------------
# G_PASS_MATCH (ds section 5.2) -- the grouping and each tolerance
# ---------------------------------------------------------------------------
def test_required_pass_set_both_expands():
    assert R.required_passes({"required_pass_set": "both"}) == ["base", "queue"]
    assert R.required_passes({"required_pass_set": "base"}) == ["base"]


def test_pass_match_groups_by_logical_cell_id():
    rows = [row(logical_cell_id="A", pass_id="base"),
            row(logical_cell_id="A", pass_id="queue"),
            row(logical_cell_id="B", pass_id="base")]
    pm = R.pass_match(rows, ["base", "queue"])
    assert pm["A"] == []
    assert pm["B"] and "missing pass" in pm["B"][0]


def test_pass_match_needs_the_same_pool_and_weights():
    rows = [row(logical_cell_id="A", pass_id="base", pool_window_set_id=1),
            row(logical_cell_id="A", pass_id="queue", pool_window_set_id=2)]
    assert any("pool_window_set_id" in m for m in R.pass_match(rows, ["base", "queue"])["A"])
    rows = [row(logical_cell_id="A", pass_id="base", cha_weight_id=7),
            row(logical_cell_id="A", pass_id="queue", cha_weight_id=9)]
    assert any("cha_weight_id" in m for m in R.pass_match(rows, ["base", "queue"])["A"])


@pytest.mark.parametrize("col,good,bad,needle", [
    ("pressure_achieved_mops", 62.0 * 1.09, 62.0 * 1.30, "achieved_mops"),
    ("probe_core_khz", 3000000 * 1.019, 3000000 * 1.05, "probe_core_khz"),
    ("pressure_dir_per_op", 0.95 + 0.14, 0.95 + 0.20, "dir_per_op"),
])
def test_pass_match_cross_pass_tolerances(col, good, bad, needle):
    ok = [row(logical_cell_id="A", pass_id="base"),
          row(logical_cell_id="A", pass_id="queue", **{col: good})]
    assert R.pass_match(ok, ["base", "queue"])["A"] == []
    off = [row(logical_cell_id="A", pass_id="base"),
           row(logical_cell_id="A", pass_id="queue", **{col: bad})]
    msgs = R.pass_match(off, ["base", "queue"])["A"]
    assert any(needle in m for m in msgs), msgs


def test_pass_match_sets_0x0400_on_every_row_of_the_group(tmp_path):
    rows = [row(logical_cell_id="A", pass_id="base"),
            row(logical_cell_id="A", pass_id="queue",
                pressure_achieved_mops=100)]
    d = write_run(tmp_path, rows, dict(MANIFEST, required_pass_set="both"))
    rc, art = R.process([d], out_dir=str(tmp_path), write=False,
                        err=open(os.devnull, "w"))
    assert rc == 1
    assert art["provenance"]["gate_tally"].get("G_PASS_MATCH") == 2
    assert art["summary"] == []          # neither row was admitted
    assert R.G_PASS_MATCH == 0x0400


def test_parked_rung_passes_the_rate_tolerance():
    """Both passes at zero delivered rate is agreement, not a 0/0 failure."""
    rows = [row(logical_cell_id="P", pass_id="base",
                pressure_target_frac=-2, pressure_achieved_mops=0),
            row(logical_cell_id="P", pass_id="queue",
                pressure_target_frac=-2, pressure_achieved_mops=0)]
    assert R.pass_match(rows, ["base", "queue"])["P"] == []


# ---------------------------------------------------------------------------
# G_FREQ, the run-level half
# ---------------------------------------------------------------------------
def _ladder(solo_of):
    fr = [0.125, 0.25, 0.5, 0.75, 1.0]
    return [row(logical_cell_id="SS.%g.rep0" % f, pressure_target_frac=f,
                matched_solo_p50_ns=solo_of(i)) for i, f in enumerate(fr)]


def test_freq_drift_passes_a_flat_ladder():
    assert R.freq_drift(_ladder(lambda i: 100.0))[0] is False


def test_freq_drift_flags_a_ramp():
    conf, why = R.freq_drift(_ladder(lambda i: 100.0 + 4.0 * i))
    assert conf is True and why


def test_freq_confounded_keeps_its_rows(tmp_path):
    d = write_run(tmp_path, _ladder(lambda i: 100.0 + 4.0 * i))
    rc, art = R.process([d], out_dir=str(tmp_path), write=False,
                        err=open(os.devnull, "w"))
    assert rc == 1                                   # the gate did fail
    assert art["provenance"]["admitted_cells"] == 5  # and nothing was dropped
    assert all(s["freq_confounded"] == "1" for s in art["summary"])


# ---------------------------------------------------------------------------
# the bandwidth bins come from the manifest, never from a hand-placed edge
# ---------------------------------------------------------------------------
def test_bin_edges_from_a_synthetic_manifest():
    edges, centers, prov = R.bin_edges(MANIFEST, ["SS", "SD", "DS", "DD"])
    # the SMALLEST ceiling defines the shared axis
    assert prov["ceiling_used_loc"] == "SS"
    assert prov["ceiling_used_gbps"] == 8.0
    assert prov["ladder_fractions"] == [0.125, 0.25, 0.5, 0.75, 0.9, 1.0]
    assert prov["targets_gbps"] == [1.0, 2.0, 4.0, 6.0, 7.2, 8.0]
    # floor bin, then a midpoint between every consecutive pair, then open top
    assert edges[0] == 0.0 and edges[1] == 0.5
    assert edges[2] == pytest.approx(1.5)
    assert edges[3] == pytest.approx(3.0)
    assert edges[-1] == float("inf")
    assert len(edges) == len(centers) + 1


def test_bin_of_places_parked_and_the_ceiling():
    edges, centers, _ = R.bin_edges(MANIFEST, ["SS"])
    assert R.bin_of(0.0, edges) == 0            # parked
    assert R.bin_of(4.0, edges) == 3            # the 0.50 rung's target
    assert R.bin_of(99.0, edges) == len(centers) - 1   # unpaced, open top
    assert R.bin_of(float("nan"), edges) == -1


def test_bin_edges_refuse_without_a_ceiling():
    edges, centers, prov = R.bin_edges({"rungs": "parked,0.5"}, ["SS"])
    assert edges == [] and centers == [] and "refused" in prov


def test_bin_edges_follow_a_shortened_ladder():
    man = dict(MANIFEST, rungs="parked,0.5,1.0,unpaced")
    _, _, prov = R.bin_edges(man, ["SS"])
    assert prov["ladder_fractions"] == [0.5, 1.0]
    assert prov["targets_gbps"] == [4.0, 8.0]


# ---------------------------------------------------------------------------
# the summary: reps are the unit, and the sample IQR is never the error bar
# ---------------------------------------------------------------------------
def _cell(loc, rep, x, delta, frac=0.5, run="r"):
    return {"run": run, "loc": loc, "rep": str(rep), "cell": "c", "pass": "base",
            "frac": frac, "x": x, "delta": delta, "gdir": 1.0,
            "freq_confounded": False}


def test_summary_error_bar_is_the_across_rep_iqr():
    edges, centers, _ = R.bin_edges(MANIFEST, ["SS"])
    # five reps at the same rung; each rep has two cells, so the rep's value is
    # its own median and the IQR is over the five, not over the ten.
    cells = []
    for rep, v in enumerate([10.0, 12.0, 14.0, 16.0, 18.0]):
        cells.append(_cell("SS", rep, 4.0, v - 1.0))
        cells.append(_cell("SS", rep, 4.0, v + 1.0))
    s = R.summarize(cells, edges, centers)
    assert len(s) == 1
    assert s[0]["n_reps"] == 5 and s[0]["n_cells"] == 10
    assert float(s[0]["delta_p50_ns_median"]) == pytest.approx(14.0)
    assert float(s[0]["delta_p50_ns_p25"]) == pytest.approx(12.0)
    assert float(s[0]["delta_p50_ns_p75"]) == pytest.approx(16.0)


def test_summary_bins_on_achieved_x_not_on_target():
    edges, centers, _ = R.bin_edges(MANIFEST, ["SS"])
    # commanded 0.50 (target 4.0 GB/s) but only 2.0 delivered: it belongs in
    # the 2.0 bin, with the rows that actually achieved 2.0 (ds section 4.3).
    s = R.summarize([_cell("SS", 0, 2.0, 5.0, frac=0.5)], edges, centers)
    assert s[0]["bin_index"] == R.bin_of(2.0, edges)


# ---------------------------------------------------------------------------
# a gated row never reaches the summary
# ---------------------------------------------------------------------------
@pytest.mark.parametrize("bit", [0x0004, 0x0040, 0x0200, 0x2000])
def test_a_set_gate_bit_never_reaches_the_summary(tmp_path, bit):
    clean = row(logical_cell_id="A", pressure_dram_gbps=4.0, delta_p50_ns=12)
    dirty = row(logical_cell_id="B", pressure_dram_gbps=4.0, delta_p50_ns=999,
                gate_flags=bit)
    d = write_run(tmp_path, [clean, dirty])
    rc, art = R.process([d], out_dir=str(tmp_path), write=False,
                        err=open(os.devnull, "w"))
    assert rc == 1
    assert art["provenance"]["admitted_cells"] == 1
    assert len(art["summary"]) == 1
    assert float(art["summary"][0]["delta_p50_ns_median"]) == pytest.approx(12.0)
    name = dict((b, n) for b, n, _ in R.GATES)[bit]
    assert art["provenance"]["gate_tally"][name] == 1


def test_an_unknown_gate_bit_is_tallied_by_number(tmp_path):
    d = write_run(tmp_path, [row(gate_flags=0x8000)])
    _, art = R.process([d], out_dir=str(tmp_path), write=False,
                       err=open(os.devnull, "w"))
    assert art["provenance"]["gate_tally"].get("bit 0x8000") == 1


# ---------------------------------------------------------------------------
# the landmarks, on a hand-built curve (ds section 4.4)
# ---------------------------------------------------------------------------
def _summary_row(loc, b, x, y, rungs="0.5"):
    return {"loc_rel": loc, "bin_index": b, "bin_center_gbps": "%.4f" % x,
            "bin_lo_gbps": "0", "bin_hi_gbps": "0",
            "x_median_gbps": "%.4f" % x, "delta_p50_ns_median": "%.4f" % y,
            "delta_p50_ns_p25": "0", "delta_p50_ns_p75": "0",
            "n_reps": 5, "n_cells": 5, "rungs": rungs}


def _curve():
    # SS bends hard after bin 2; SD stays almost linear; DS follows SS.
    ss = [0.0, 10.0, 20.0, 60.0, 120.0]
    sd = [0.0, 9.0, 18.0, 25.0, 30.0]
    ds = [0.0, 10.0, 19.0, 55.0, 100.0]
    out = []
    for loc, ys in (("SS", ss), ("SD", sd), ("DS", ds)):
        for i, y in enumerate(ys):
            out.append(_summary_row(loc, i, float(i), y,
                                    rungs="1,unpaced" if i == 4 else "0.5"))
    return out


def test_landmark_max_separation():
    lm = {r["key"]: r for r in R.landmarks(_curve())
          if r["landmark"] == "MAX_SEPARATION"}
    assert lm["SS-SD"]["bin_index"] == 4
    assert float(lm["SS-SD"]["value"]) == pytest.approx(90.0)
    assert lm["SS-DS"]["bin_index"] == 4
    assert float(lm["SS-DS"]["value"]) == pytest.approx(20.0)


def test_landmark_max_separation_needs_both_curves_in_the_bin():
    """A bin with only SS in it cannot be the most separated bin."""
    curve = [r for r in _curve()
             if not (r["loc_rel"] in ("SD", "DS") and int(r["bin_index"]) == 4)]
    lm = {r["key"]: r for r in R.landmarks(curve)
          if r["landmark"] == "MAX_SEPARATION"}
    assert lm["SS-SD"]["bin_index"] == 3
    assert lm["SS-DS"]["bin_index"] == 3


def test_landmark_first_knee_is_the_lowest_bin_past_2x():
    lm = [r for r in R.landmarks(_curve()) if r["landmark"] == "FIRST_KNEE"]
    # opening slope is 10 ns per GB/s; bins 2->3 jump to 40, which is > 2x.
    assert len(lm) == 1
    assert lm[0]["bin_index"] == 3
    assert float(lm[0]["value"]) == pytest.approx(40.0)


def test_landmark_first_knee_absent_on_a_straight_line():
    straight = [_summary_row("SS", i, float(i), 10.0 * i) for i in range(5)]
    notes = []
    assert not [r for r in R.landmarks(straight, notes)
                if r["landmark"] == "FIRST_KNEE"]
    assert any("does not bend" in n for n in notes)


@pytest.mark.parametrize("ys", [
    [0.0, -1.0, 5.0, 30.0, 90.0],     # a NEGATIVE opening slope
    [0.0, 0.0, 5.0, 30.0, 90.0],      # a FLAT one
])
def test_landmark_first_knee_declines_on_a_non_positive_opening_slope(ys):
    """2 x a negative or zero slope is not a threshold, so no knee is emitted.

    The bottom of the ladder is the parked rung and the lightest paced one,
    where delta_p50_ns is noise around zero.  Taking 2 x that as the bar would
    put the "knee" on the first bit of noise and send nine Phase 3 reps to a
    point nobody chose.
    """
    curve = [_summary_row("SS", i, float(i), y) for i, y in enumerate(ys)]
    notes = []
    assert not [r for r in R.landmarks(curve, notes)
                if r["landmark"] == "FIRST_KNEE"]
    assert any("opening slope" in n for n in notes)


def test_landmark_first_knee_needs_three_bins():
    notes = []
    R.landmarks([_summary_row("SS", i, float(i), 10.0 * i) for i in range(2)],
                notes)
    assert any("at least 3" in n for n in notes)


def test_landmark_notes_reach_provenance(tmp_path):
    rows = [row(logical_cell_id="SS.%g.rep0" % f, pressure_target_frac=f,
                pressure_dram_gbps=8.0 * f, delta_p50_ns=0.0)
            for f in (0.125, 0.25, 0.5, 0.75, 1.0)]
    d = write_run(tmp_path, rows)
    _, art = R.process([d], out_dir=str(tmp_path), write=False,
                       err=open(os.devnull, "w"))
    assert any("FIRST_KNEE undefined" in n
               for n in art["provenance"]["landmark_notes"])


def test_landmark_unpaced_is_one_row_per_loc_rel():
    lm = [r for r in R.landmarks(_curve()) if r["landmark"] == "UNPACED"]
    assert sorted(r["loc_rel"] for r in lm) == ["DS", "SD", "SS"]
    assert all(int(r["bin_index"]) == 4 for r in lm)


def test_landmarks_render_as_csv():
    txt = R.csv_text(R.LANDMARK_COLS, R.landmarks(_curve()))
    assert txt.splitlines()[0] == ",".join(R.LANDMARK_COLS)
    assert "MAX_SEPARATION" in txt and "FIRST_KNEE" in txt and "UNPACED" in txt


# ---------------------------------------------------------------------------
# the three artifacts, and the exit code
# ---------------------------------------------------------------------------
def test_writes_the_three_artifacts(tmp_path):
    d = write_run(tmp_path, [row()])
    out = tmp_path / "out"
    out.mkdir()
    rc, _ = R.process([d], out_dir=str(out), write=True,
                      err=open(os.devnull, "w"))
    assert rc == 0
    for name in ("summary_interC.csv", "landmarks.csv", "provenance.json"):
        assert (out / "data" / name).exists()
    prov = json.loads((out / "data" / "provenance.json").read_text())
    assert prov["schema_version"] == 2
    assert prov["bins"]["ceiling_used_loc"] == "SS"
    assert prov["runs"][0]["required_pass_set"] == ["base"]
    assert "loaded_p25_ns" in prov["error_bar"]


def test_clean_run_exits_zero(tmp_path):
    rows = [row(logical_cell_id="SS.%g.rep0" % f, pressure_target_frac=f,
                pressure_dram_gbps=8.0 * f, delta_p50_ns=10.0 * f)
            for f in (0.125, 0.25, 0.5, 0.75, 1.0)]
    d = write_run(tmp_path, rows)
    rc, art = R.process([d], out_dir=str(tmp_path), write=False,
                        err=open(os.devnull, "w"))
    assert rc == 0
    assert art["provenance"]["gate_tally"] == {}


def test_selftest_is_green():
    assert R.selftest() == 0


# ---------------------------------------------------------------------------
# REGRESSION 2026-08-27: gate_flags is written "0x%04x" by gd_row_fmt(), and
# float("0x0020") RAISES. Reading it through the tolerant float helper with a
# 0.0 default therefore made every cell look gate-clean, and the reducer
# published a summary that admitted gated cells. These fixtures use the hex
# form the C binary actually writes, which the older ones did not.
# ---------------------------------------------------------------------------

def test_gate_int_parses_the_hex_form_the_c_writes():
    assert R.gate_int("0x0000") == 0
    assert R.gate_int("0x0020") == 0x0020
    assert R.gate_int("0x2018") == 0x2018
    assert R.gate_int("0") == 0
    assert R.gate_int("") == 0
    assert R.gate_int(None) == 0
    # unparseable is "nothing about this cell passed", never a clean 0
    assert R.gate_int("bogus") == 0x3FFF


def test_a_hex_gated_row_never_reaches_the_summary(tmp_path):
    """The whole point: a HEX gate_flags must reject, where the older decimal
    fixtures could not tell the broken parse from the working one."""
    rows = [row(logical_cell_id="ladder.SS.0.5.rep%d" % i, loc_rel="SS",
                pressure_target_frac="0.5", rep=str(i), gate_flags="0x0020")
            for i in range(3)]
    d = write_run(tmp_path, rows)
    rc, _art = R.process([str(d)], out_dir=str(tmp_path / "out"), write=False)
    assert rc == 1, "a run whose every cell carries 0x0020 must not exit 0"
