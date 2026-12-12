"""Both matrix generators against the FROZEN csv files.

python/experiments/cxl_corner_pmon_refresh/coverage.csv is the authority: the C
generator (ccr_plan.c) and the Python one (matrix.py) each have to reproduce it
row for row, or `matrix.csv` cannot be joined back to it.

The trap these tests exist for is the ds's own: the matrix is 84 rows, not 96.
State I has NO HOLDER, so it may not be counted once per flusher.

No hardware, no root.
"""
import csv
import importlib.util
import pathlib
import subprocess

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
MATRIX_PY = REPO / "python/experiments/cxl_corner_pmon_refresh/matrix.py"
COVERAGE = REPO / "python/experiments/cxl_corner_pmon_refresh/coverage.csv"
FLUSH = REPO / "python/experiments/cxl_corner_pmon_refresh/flush_coverage.csv"


def _load():
    spec = importlib.util.spec_from_file_location("ccr_matrix", MATRIX_PY)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


matrix = _load()


def test_demand_matches_frozen_coverage_row_for_row():
    cov = list(csv.DictReader(open(COVERAGE, newline="")))
    gen = matrix.demand_cells()
    assert len(cov) == 84
    assert len(gen) == 84
    for c, g in zip(cov, gen):
        assert c["corner"] == g["corner"]
        assert c["home"] == g["home"]
        assert c["holder"] == g["holder"]
        assert c["state"] == g["state"]
        assert c["opcode"] == g["opcode"]
        assert int(c["path"]) == g["path"]
        assert c["phase"] == g["phase"]


def test_state_i_is_not_counted_per_flusher():
    gen = matrix.demand_cells()
    i_cells = [c for c in gen if c["state"] == "I"]
    assert len(i_cells) == 12, "state I must give 6 rows per home, not 12 (84, not 96)"
    assert all(c["holder"] == "none" for c in i_cells)


def test_opcode_and_home_balance():
    gen = matrix.demand_cells()
    for op, _ in matrix.OPCODES:
        assert sum(1 for c in gen if c["opcode"] == op) == 14
    assert sum(1 for c in gen if c["home"] == "LS") == 42
    assert sum(1 for c in gen if c["home"] == "RS") == 42
    assert len({c["corner"] for c in gen}) == 84


def test_phase_b_is_ls_home_reads_only():
    b = [c for c in matrix.demand_cells() if c["phase"] == "B"]
    assert len(b) == 12
    assert all(c["home"] == "LS" for c in b)
    assert all(c["opcode"] not in matrix.WRITES for c in b)


def test_phase_selection_reuses_b_inside_c():
    cells = matrix.demand_cells()
    assert len(matrix.select(cells, "B")) == 12
    # C is the OTHER 72; B's twelve are reused, not re-measured.
    assert len(matrix.select(cells, "C")) == 72
    assert not (set(c["cell_id"] for c in matrix.select(cells, "B")) &
                set(c["cell_id"] for c in matrix.select(cells, "C")))
    assert len(matrix.select(cells, "B")) + len(matrix.select(cells, "C")) == 84
    assert len(matrix.select(cells, "D")) == 12
    assert matrix.select(cells, "A") == []
    assert matrix.select(cells, "F") == []
    with pytest.raises(ValueError):
        matrix.select(cells, "Z")


def test_flush_matrix_never_arms_device_bias():
    fl = matrix.flush_cells()
    assert len(fl) == 26
    assert all(r["d2h_bypass"] == 0 for r in fl), \
        "FD is 'flush the device cache', NOT Device Bias -- a 1 here arms the " \
        "known host-crash condition"


def test_flush_cross_partition_controls_disagree_on_purpose():
    fl = matrix.flush_cells()
    x = [r for r in fl if r["role"] == "cross_partition_control"]
    assert len(x) == 2
    for r in x:
        seeded_hdm = r["home"] == "HDM"
        flushes_hdm = r["expected_partition"] == "HDM_cache"
        assert seeded_hdm != flushes_hdm, \
            f"{r['cell_id']}: a cross-partition control whose partitions agree is not one"


def test_addressed_hdm_flush_carries_target_hdm():
    for r in matrix.flush_cells():
        if r["flush_op"] == "F" and r["home"] == "HDM":
            assert r["flush_target_hdm"] == 1
        if r["flush_op"] in ("FH", "FD"):
            assert r["flush_target_hdm"] == 0, "a bulk flush is addressless"


@pytest.mark.skipif(not (REPO / "bin/ccr_plan_test").exists(),
                    reason="bin/ccr_plan_test not built")
def test_c_generator_agrees():
    r = subprocess.run([str(REPO / "bin/ccr_plan_test")], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
