"""End-to-end tests for the `dram_bwlat` reducer, on a synthetic result.csv.

The reducer's own --selftest pins its pure helpers. This file pins the thing a
helper test cannot: that a whole file goes in and the right rows come out --
the phase filter, the pass filter, the two reducer gates, the parked cell's
x = 0, and the tables the run is read from.

Run by `make check` via `python3 -m pytest python -q`. pytest only; the figure
is not drawn here (matplotlib must never become a tests dependency).
"""

import csv
import importlib.util
import os
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location(
    "reduce_dram_bwlat", HERE / "reduce_dram_bwlat.py")
red = importlib.util.module_from_spec(spec)
spec.loader.exec_module(red)


def header():
    """The frozen header, read from the C source so the two cannot drift."""
    src = (HERE.parents[2] / "src/experiments/dram_bwlat/db_plan.h").read_text()
    import re
    m = re.search(r"#define DB_CSV_HEADER\s*\\\n(.*?)\n\n", src, re.S)
    return "".join(re.findall(r'"([^"]*)"', m.group(1))).split(",")


COLS = header()


def mkrow(**kw):
    r = {c: "" for c in COLS}
    r["schema_version"] = str(red.SCHEMA_MIN)
    r["run_id"] = "t"
    r["rep"] = "0"
    r["gate_mask"] = "0x0"
    r["pass_id"] = "ladder.base"
    r["requester_kind"] = "host_core"
    r["pressure_completed_ops"] = "1000"
    r["phase_time_ns"] = "1e6"
    r["probe_core_khz"] = "3000"
    r["solo_interp_ns"] = "100"
    r["loaded_latency_ns"] = "110"
    r.update({k: str(v) for k, v in kw.items()})
    r["logical_cell_id"] = (f"{r['probe_path']}.{r['imc_rel']}."
                            f"{r['rate_level']}.r{r['rep']}")
    return r


def write(tmp, rows):
    p = tmp / "result.csv"
    with open(p, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=COLS)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    return p


EVEN = "|".join(["0.2500"] * 4)
SKEW = "|".join(["0.4000", "0.2000", "0.2000", "0.2000"])


def base_rows():
    rows = []
    for rep in range(3):
        for rel, y in (("same_imc", 20 + rep), ("different_imc", rep - 1)):
            rows.append(mkrow(probe_path="IntraC", imc_rel=rel,
                              rate_level="0.50", rep=rep,
                              pressure_cha_vector=EVEN,
                              pressure_dram_gbps="16.0",
                              delta_latency_ns=y))
    return rows


def test_reduces_a_clean_file(tmp_path):
    write(tmp_path, base_rows())
    rows = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(rows)
    recs = red.summarise(rows, extra)
    assert len(recs) == 2, recs
    same = [r for r in recs if r["imc_rel"] == "same_imc"][0]
    assert same["n_rep"] == 3
    assert same["delta_ns_med"] == 21.0
    assert (same["delta_ns_p25"], same["delta_ns_p75"]) == (20.0, 22.0)
    assert same["x_gbps_med"] == 16.0
    assert same["imc_rel_label"] == "same IMC"


def test_a_c_side_gate_removes_the_row(tmp_path):
    rows = base_rows()
    rows[0]["gate_mask"] = "0x40"          # G_RATE
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    recs = red.summarise(got, red.apply_reducer_gates(got))
    same = [r for r in recs if r["imc_rel"] == "same_imc"][0]
    assert same["n_rep"] == 2, "a rejected cell must not reach the curve"


def test_mismatched_cha_vectors_fail_both_arms(tmp_path):
    rows = base_rows()
    rows[1]["pressure_cha_vector"] = SKEW   # the diff arm of rep 0
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(got)
    hit = [r for r in got if extra[id(r)] & red.G_CHA_MATCH]
    assert len(hit) == 2, "both arms of the pair carry the bit"
    assert {r["imc_rel"] for r in hit} == {"same_imc", "different_imc"}
    recs = red.summarise(got, extra)
    for r in recs:
        assert r["n_rep"] == 2, "rep 0 is gone from BOTH curves"


def test_phase_and_pass_filters(tmp_path):
    rows = base_rows()
    rows.append(mkrow(probe_path="IntraC", imc_rel="same_imc", rate_level="0.50",
                      rep="7", pressure_cha_vector=EVEN,
                      pressure_dram_gbps="16.0", delta_latency_ns="999",
                      pass_id="warmup.base"))
    rows.append(mkrow(probe_path="IntraC", imc_rel="same_imc", rate_level="0.50",
                      rep="8", pressure_cha_vector=EVEN,
                      pressure_dram_gbps="16.0", delta_latency_ns="888",
                      pass_id="calib.base"))
    rows.append(mkrow(probe_path="IntraC", imc_rel="same_imc", rate_level="0.50",
                      rep="9", pressure_cha_vector=EVEN,
                      pressure_dram_gbps="16.0", delta_latency_ns="777",
                      pass_id="ladder.queue"))
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    recs = red.summarise(got, red.apply_reducer_gates(got))
    same = [r for r in recs if r["imc_rel"] == "same_imc"][0]
    assert same["n_rep"] == 3, "warmup, calib and the queue pass stay off the curve"
    # ...but they are still in the file the run is audited from.
    red.write_tables(str(tmp_path / "analysis"), got,
                     red.apply_reducer_gates(got), recs)
    gates = list(csv.DictReader(open(tmp_path / "analysis" / "gates.csv")))
    assert len(gates) == len(got), "gates.csv keeps EVERY cell, dropped or not"
    assert {g["phase"] for g in gates} == {"ladder", "warmup", "calib"}


def test_a_parked_cell_sits_at_x_zero(tmp_path):
    """A parked cell issues no pressure op, so any bandwidth it measures is
    somebody else's. It belongs at x = 0 with the residual recorded."""
    rows = [mkrow(probe_path="InterC", imc_rel="same_imc", rate_level="parked",
                  rep=r, pressure_cha_vector="|".join(["0.0000"] * 4),
                  pressure_dram_gbps="3.2", delta_latency_ns="0.5")
            for r in range(3)]
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    recs = red.summarise(got, red.apply_reducer_gates(got))
    assert len(recs) == 1
    assert recs[0]["x_gbps_med"] == 0.0
    assert recs[0]["parked_residual_gbps"] == 3.2


def test_an_old_schema_is_refused(tmp_path):
    rows = base_rows()
    for r in rows:
        r["schema_version"] = "2"
    write(tmp_path, rows)
    try:
        red.load(tmp_path / "result.csv")
    except SystemExit as e:
        assert "schema_version" in str(e)
    else:
        raise AssertionError("an older schema must be refused, not reinterpreted")


def test_summary_text_names_every_failed_gate(tmp_path):
    rows = base_rows()
    rows[0]["gate_mask"] = "0x41"           # G_PATH | G_RATE
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(got)
    txt = red.summary_text(got, extra, red.summarise(got, extra))
    assert "G_PATH" in txt and "G_RATE" in txt
    assert "ladder" in txt


def test_selftest_passes():
    assert red.selftest() == 0
