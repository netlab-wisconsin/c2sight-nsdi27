"""Pin the matrix runner's bookkeeping: the grid enumeration, the cell-complete
rule (resume), the summary extraction and the trace eligibility gate.

Design: doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md sections 4.1, 5.3, 7.
No hardware, no root; the only binary touched is bin/tl_sim, and only when it
exists (the sample-trace cell is skipped otherwise).
"""
import csv
import importlib.util
import json
import os
import pathlib
import shutil

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
SAMPLE = REPO / "tests/unit/data/tlt_sample"
TL_SIM = REPO / "bin/tl_sim"


def _load():
    p = REPO / "python/experiments/track_less_trace_sim/run_matrix.py"
    spec = importlib.util.spec_from_file_location("tl_run_matrix", p)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


rm = _load()


def test_the_default_grid_is_the_ds_first_round():
    assert rm.GRID["policies"] == ["nc", "c", "mix"]
    assert rm.GRID["homes"] == ["LS", "RS"]
    assert rm.GRID["caches"] == [65536, 262144, 1048576, 4194304, 16777216]
    assert rm.GRID["rates_m"] == [100, 200, 400, 800, 1600, 2400, 4800, 9600]
    assert 400 in rm.GRID["rates_m"], "the single-issue 400 MHz reference point must be on the grid"


def test_enumeration_is_the_full_product_and_names_are_unique():
    traces = [{"trace_id": "t1", "dir": "/x/t1", "records_mem": 10},
              {"trace_id": "t2", "dir": "/x/t2", "records_mem": 20}]
    cells = rm.enumerate_cells(traces, rm.GRID)
    assert len(cells) == 2 * 3 * 2 * 5 * 8
    assert len({c["cell"] for c in cells}) == len(cells)
    c = cells[0]
    assert c["cell"] == "t1/nc_65536B_100M_LS"
    a = rm.parse_args(["--dry-run"])
    cmd = rm.cell_cmd(a, c, pathlib.Path("/out"))
    for flag in ("--profile", "--trace", "--policy", "--home", "--cache-bytes", "--rate", "--out-dir", "--run-id"):
        assert flag in cmd, flag
    assert cmd[cmd.index("--rate") + 1] == "100000000", "rates are given in Maccess/s and passed in access/s"


def test_pilot_grid_and_trace_eligibility(tmp_path):
    a = rm.parse_args(["--pilot", "--dry-run"])
    assert a.grid["rates_m"] == [400, 4800] and a.grid["caches"] == [65536, 16777216]
    # the sample directory passes the four required trace gates only if its manifest says so
    rec = rm.trace_record(SAMPLE)
    assert rec["trace_id"] == "tlt_sample" and rec["records_mem"] == 32
    assert rec["eligible"] is True, rec["why"]
    # a directory whose manifest fails G-T2 is skipped, never run
    bad = tmp_path / "bad_trace"
    shutil.copytree(SAMPLE, bad)
    m = json.load(open(bad / "trace_manifest.json"))
    m["gates"]["G-T2"] = {"pass": False, "why": "unsupported_in_roi=3"}
    json.dump(m, open(bad / "trace_manifest.json", "w"))
    rec = rm.trace_record(bad)
    assert rec["eligible"] is False and "G-T2" in rec["why"]


def test_cell_done_needs_selfcheck_and_no_false_gate(tmp_path):
    d = tmp_path / "cell"
    (d / "raw").mkdir(parents=True)
    assert rm.cell_done(d) == (False, None)
    json.dump({"selfcheck_pass": True}, open(d / "manifest.json", "w"))
    gates = [{"gate": i, "pass": (None if i in (1, 8, 9, 11) else True)} for i in range(1, 12)]
    json.dump(gates, open(d / "raw/gates.json", "w"))
    ok, gm = rm.cell_done(d)
    assert ok is True and gm[2] is True and gm[9] is None
    gates[4]["pass"] = False
    json.dump(gates, open(d / "raw/gates.json", "w"))
    assert rm.cell_done(d)[0] is False, "one false gate makes the cell incomplete"
    json.dump(gates, open(d / "raw/gates.json", "w"))
    json.dump({"selfcheck_pass": False}, open(d / "manifest.json", "w"))
    assert rm.cell_done(d)[0] is False


@pytest.mark.skipif(not TL_SIM.exists(), reason="bin/tl_sim not built")
def test_one_sample_cell_end_to_end_and_resume(tmp_path):
    """One real cell on the sample trace, then a resume that must skip it."""
    argv = ["--traces", str(SAMPLE), "--policies", "c", "--homes", "LS", "--caches", "65536",
            "--rates", "400", "--workers", "1", "--out-dir", str(tmp_path), "--run-id", "m", "--quiet"]
    assert rm.main(argv) == 0
    run = tmp_path / "m"
    man = json.load(open(run / "manifest.json"))
    assert man["n_cells"] == 1 and man["n_complete"] == 1
    rec = man["cells"][0]
    assert rec["status"] == "complete" and rec["rc"] == 0 and rec["peak_rss_kb"] > 0 and rec["gates"]["1"] is True
    rows = list(csv.DictReader(open(run / "summary.csv")))
    assert len(rows) == 1
    r = rows[0]
    assert r["issued"] == "32" and r["completed"] == "32", r
    assert r["sf_insert"] == "17" and r["tor_alloc_prq"] == "17", r      # 17 unique lines in the sample
    assert float(r["lat_mean_ns"]) > 0
    with open(run / "matrix.csv") as f:
        header = f.readline().strip().split(",")
    assert header[0] == "trace_id" and "metric" in header
    gates = list(csv.DictReader(open(run / "gates.csv")))
    assert gates[0]["gate1"] == "true" and gates[0]["gate9"] == "null"
    # resume: the complete cell is kept, nothing re-runs
    assert rm.main(argv[:-1] + ["--resume", str(run), "--quiet"]) == 0
    man2 = json.load(open(run / "manifest.json"))
    assert man2["cells"][0]["skipped"] is True and man2["n_complete"] == 1
