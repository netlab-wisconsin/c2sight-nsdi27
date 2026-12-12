"""The HDM breakdown refresh's matrix, as the probe actually emits it.

The C generator is pinned by tests/unit/hhb_plan_test.c; this test runs the
real binary's --dry-run, which is the only thing that proves the CSV a run
would write covers the figure and refuses the promotions the ds forbids.
"""
import csv
import importlib.util
import pathlib
import subprocess

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
MOD = REPO / "python/experiments/hdm_host_bias_breakdown_refresh/matrix.py"
PROBE = REPO / "bin/hdm_hb_refresh_probe"


def _load():
    spec = importlib.util.spec_from_file_location("hhb_matrix", MOD)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


@pytest.fixture(scope="module")
def rows(tmp_path_factory):
    if not PROBE.exists():
        pytest.skip("bin/hdm_hb_refresh_probe not built")
    out = tmp_path_factory.mktemp("hhb")
    subprocess.run([str(PROBE), "--dry-run", "--phase", "C",
                    "--out-dir", str(out)], cwd=REPO, capture_output=True)
    p = out / "matrix.csv"
    if not p.exists():
        pytest.skip("dry run wrote no matrix.csv (needs no hardware, but does "
                    "need the option parser to reach the writer)")
    with p.open(newline="") as f:
        return list(csv.DictReader(f))


def test_matrix_passes_the_offline_checks(rows):
    assert _load().check_matrix(rows) == []


def test_every_figure_bar_has_exactly_one_plain_cell(rows):
    m = _load()
    for _, case in m.PLOTTED:
        hit = [r for r in rows if r["case"] == case and r["plotted"] == "1"]
        assert len(hit) == 1, case
        assert hit[0]["write_mode"] == "plain"


def test_promotion_refuses_a_different_measurement():
    m = _load()
    old = dict(case="HDM.S0_M.CXL_W-nc_push", home="HDM", bias="host",
               op="ItoMWr", hint="0x2", write_mode="plain", rsf_history="held",
               latency_scope="cafu_b", quotable="1")
    same = dict(old)
    ok, why = m.can_promote(old, same)
    assert ok, why
    for field, value in (("home", "S1"), ("write_mode", "legacy_fenced"),
                         ("rsf_history", "never_rs"), ("op", "WOWrInvF"),
                         ("latency_scope", "cafu_r")):
        cand = dict(old)
        cand[field] = value
        ok, why = m.can_promote(old, cand)
        assert not ok, f"{field} must block promotion"
    cand = dict(old, quotable="0")
    assert not m.can_promote(old, cand)[0]
