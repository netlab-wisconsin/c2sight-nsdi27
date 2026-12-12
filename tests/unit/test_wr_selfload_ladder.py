"""The write self-load ladder's arithmetic and the reducer's frozen schema.

Design spec: doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md sections 4.2 and 7.3.

NO HARDWARE.  Everything here is the runner's rung arithmetic, the group set
each pressure kernel carries, and the reducer's column contract; the reducer
is exercised against a synthetic run tree written into tmp_path.
"""
import csv
import importlib.util
import json
import os
import struct
import subprocess
import sys

import pytest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
RUNNER = os.path.join(REPO, "python", "experiments", "host_bw_lat",
                      "run_wr_ladder.py")
REDUCER = os.path.join(REPO, "python", "experiments", "host_bw_lat",
                       "reduce_wr_selfload.py")


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


@pytest.fixture(scope="module")
def runner():
    return _load(RUNNER, "run_wr_ladder")


# ---------------------------------------------------------------- ladder ---

def test_ladder_is_nine_rungs_parked_to_unpaced(runner):
    lad = runner.ladder(100.0)
    assert len(lad) == 9
    assert lad[0] == "0"
    assert lad[-1] == "unpaced"


def test_ladder_rungs_are_eighths_of_the_ceiling(runner):
    lad = runner.ladder(80.0)
    assert [float(x) for x in lad[1:-1]] == [10.0, 20.0, 30.0, 40.0,
                                             50.0, 60.0, 70.0]


def test_ladder_ascends_for_any_ceiling(runner):
    for c in (1.0, 7.3, 76.5944, 102.3192, 1000.0):
        mids = [float(x) for x in runner.ladder(c)[1:-1]]
        assert mids == sorted(mids)
        assert 0 < mids[0] and mids[-1] < c


def test_wb_group_set_swaps_the_read_class_for_the_two_write_classes(runner):
    """tor_drd is IA_MISS_DRD -- the read chase's class.  The self-load ladder
    has no read victim, so carrying it would produce a column describing a
    request this kernel never issues."""
    assert "tor_drd" not in runner.GROUPS["wb"]
    assert "tor_clflush" in runner.GROUPS["wb"]
    assert "tor_rfo" in runner.GROUPS["wb"]
    assert "tor_drd" in runner.GROUPS["wr"]      # the old family is untouched


def test_the_two_kernels_never_share_a_directory_family(runner):
    assert runner.FAMILY["wb"] != runner.FAMILY["wr"]


def test_selftest_exits_clean():
    r = subprocess.run([sys.executable, RUNNER, "--selftest"],
                       capture_output=True, text=True, cwd=REPO)
    assert r.returncode == 0, r.stdout + r.stderr


def test_phase1_refuses_without_a_measured_ceiling(runner):
    """The wb ceilings start as None.  A ladder spaced on a guessed ceiling is
    not the ladder the ds describes, so the runner must refuse rather than
    fall back to the wr numbers."""
    if runner.CEILING["wb"]["s1mem"] is not None:
        pytest.skip("wb ceiling has been measured and written in")
    r = subprocess.run([sys.executable, RUNNER, "--pressure-dir", "wb",
                        "--arms", "s1mem", "--dry-run"],
                       capture_output=True, text=True, cwd=REPO)
    assert r.returncode != 0
    assert "phase0" in (r.stdout + r.stderr)


# --------------------------------------------------------------- reducer ---

# The probe's schema-8 columns the reducer actually reads.
_ROW = {
    "valid": "1", "rep": "1", "target_bw_gib_s": "0", "achieved_bw_gib_s": "0",
    "lat_p50_ns": "100.0", "lat_p95_ns": "150.0", "delta_p50_ns": "0",
    "victim_samples": "8000", "pressure_completed_bytes": "0",
    "tor_inserts": "", "tor_occupancy": "", "cha_ev2": "0", "cha_ev3": "0",
    "tor_inserts_home": "", "tor_occupancy_home": "",
    "cha_ev2_home": "0", "cha_ev3_home": "0",
    "wpq_inserts": "", "wpq_occupancy": "",
    "imc_cas_rd": "0", "imc_cas_wr": "0",
    "m2m_dir_lookup": "0", "m2m_dir_update": "0",
    "pressure_dir": "wb", "flush_insn": "clflush", "press_seed_lines": "0",
}
_U = 2.3          # the reducer's uncore GHz


def _run_dir(root, fam, arm, stamp, group, rows, vectors=()):
    d = os.path.join(root, "log", "host_bw_lat",
                     "%s_%s_%s_%s" % (fam, arm, stamp, group))
    os.makedirs(os.path.join(d, "raw_datadir"), exist_ok=True)
    json.dump({"tsc_per_ns": 1.0}, open(os.path.join(d, "manifest.json"), "w"))
    with open(os.path.join(d, "result.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(_ROW))
        w.writeheader()
        for r in rows:
            w.writerow(r)
    for name, ticks in vectors:
        with open(os.path.join(d, "raw_datadir", name), "wb") as fh:
            fh.write(struct.pack("<%dI" % len(ticks), *ticks))
    return d


def _cell(**kw):
    r = dict(_ROW)
    r.update({k: str(v) for k, v in kw.items()})
    return r


@pytest.fixture
def wb_tree(tmp_path):
    """A two-rung synthetic wb ladder: parked, then one loaded rung.

    Numbers are chosen so every derived figure is checkable by hand:
      ingress  occ/ins = 23 000 000 / 1 000 000 / 2.3 GHz = 10.0 ns
      clflush  occ/ins = 69 000 000 / 1 000 000 / 2.3 GHz = 30.0 ns
      parked p50 = 100 ns  ->  core_ns = 100 - 30 = 70.0
    """
    root = str(tmp_path)
    ops = 1_000_000                      # flushed lines in the loaded window
    loaded = dict(target_bw_gib_s="50", achieved_bw_gib_s="50",
                  pressure_completed_bytes=str(ops * 64),
                  press_seed_lines=str(ops), lat_p50_ns="400.0")
    for grp, occ, ins in (("occ", 0, 0), ("ingress", 23_000_000, 1_000_000),
                          ("tor_clflush", 69_000_000, 1_000_000),
                          ("tor_rfo", 46_000_000, 1_000_000),
                          ("torq_remote", 0, 0), ("torq_wbq", 0, 0)):
        rows = [_cell(tor_occupancy=occ, tor_inserts=ins),
                _cell(tor_occupancy=occ * 2, tor_inserts=ins, **loaded)]
        vec = ()
        if grp == "occ":
            vec = (("c1.t.rep1.co_run.u32", [100] * 64),
                   ("c2.t.rep1.co_run.u32", [400] * 64))
        _run_dir(root, "wbladder", "s1mem", "T", grp, rows, vec)
    return root


def _reduce(root, fam="wbladder", arm="s1mem", stamp="T"):
    r = subprocess.run([sys.executable, REDUCER, arm, stamp, fam, root],
                       capture_output=True, text=True, cwd=root,
                       env=dict(os.environ, PYTHONPATH=os.path.join(REPO, "python")))
    assert r.returncode == 0, r.stdout + r.stderr
    out = os.path.join(root, "log", "host_bw_lat",
                       "%s_%s_%s_analysis" % (fam, arm, stamp),
                       "wr_decomp_summary.csv")
    return r.stdout, list(csv.DictReader(open(out, newline="")))


def test_reducer_writes_the_frozen_column_set(wb_tree):
    _, rows = _reduce(wb_tree)
    got = list(rows[0])
    # the 2026-09-02 set, unchanged and in order
    assert got[:23] == [
        "target", "ach_gib_s", "p50", "p25", "p75", "p95", "stall_frac",
        "delta", "ia_res", "drd_res", "ing_res", "rej_per_ins",
        "rrq_res", "wbq_res", "wbq_ins_op", "wbq_ins_op2", "rrq_ins_op",
        "wpq_res_cyc", "wpq_res_ns",
        "cas_rd_op", "cas_wr_op", "dir_lk_op", "dir_up_op"]
    # then the five the self-load kernel adds
    assert got[23:] == ["clf_res", "clf_ins_op", "rfo_res", "rfo_ins_op",
                        "core_ns",
                        # appended 2026-09-04: the probe's mean latency
                        "mean"]


def test_class_windows_are_occupancy_over_inserts_in_ns(wb_tree):
    _, rows = _reduce(wb_tree)
    parked = [r for r in rows if float(r["target"]) == 0][0]
    assert float(parked["ing_res"]) == pytest.approx(10.0, abs=0.01)
    assert float(parked["clf_res"]) == pytest.approx(30.0, abs=0.01)
    assert float(parked["rfo_res"]) == pytest.approx(20.0, abs=0.01)


def test_core_ns_exists_only_on_the_parked_rung(wb_tree):
    """ds section 7.3 and blind spot 6.  Under load the CLFlush class is >99 %
    pressure, so p50 - clf would subtract somebody else's mean from the
    probe's median; the cell must stay empty rather than carry that."""
    _, rows = _reduce(wb_tree)
    by_t = {float(r["target"]): r for r in rows}
    assert float(by_t[0]["core_ns"]) == pytest.approx(70.0, abs=0.01)
    assert by_t[50.0]["core_ns"] == ""


def test_core_ns_does_not_subtract_the_ingress_window(wb_tree):
    """The parked IRQ window is ambient, not the probe's (measured 119x more
    inserts than victim samples), and subtracting it drove Core negative on
    the real run.  Pin the formula so it cannot come back."""
    _, rows = _reduce(wb_tree)
    parked = [r for r in rows if float(r["target"]) == 0][0]
    core, p50 = float(parked["core_ns"]), float(parked["p50"])
    assert core == pytest.approx(p50 - float(parked["clf_res"]), abs=0.01)
    assert core != pytest.approx(
        p50 - float(parked["clf_res"]) - float(parked["ing_res"]), abs=0.01)


def test_clf_and_rfo_per_op_ratios_only_appear_under_load(wb_tree):
    _, rows = _reduce(wb_tree)
    by_t = {float(r["target"]): r for r in rows}
    assert by_t[0]["clf_ins_op"] == ""
    assert by_t[0]["rfo_ins_op"] == ""
    assert float(by_t[50.0]["clf_ins_op"]) == pytest.approx(1.0, abs=0.01)
    assert float(by_t[50.0]["rfo_ins_op"]) == pytest.approx(1.0, abs=0.01)


def test_gates_are_reported_for_every_loaded_rung(wb_tree):
    """A gate with no counter behind it must read FAIL, not silence: an
    undecided gate that prints nothing is indistinguishable from a clean run.
    Here cas_wr/op is 0, so G-cas fails and the line must say so."""
    out, _ = _reduce(wb_tree)
    assert "G-op" in out or "G-cas" in out
    assert "FAIL" in out                       # cas_* are 0 in the fixture
    body = out.split("ds section 5.2 gates")[1]
    assert "50.0" in body                      # the loaded rung is judged
    assert body.count("PASS") + body.count("FAIL") == 1   # parked is not


def test_wr_family_still_reduces_with_the_old_five_groups(tmp_path):
    """The NT-store family must keep working, with the five new columns empty
    -- it has no CLFlush class window at all."""
    root = str(tmp_path)
    for grp in ("occ", "tor_drd", "ingress", "torq_remote", "torq_wbq"):
        _run_dir(root, "wrladder", "s1mem", "T", grp,
                 [_cell(tor_occupancy=23_000_000, tor_inserts=1_000_000)])
    _, rows = _reduce(root, fam="wrladder")
    assert rows and rows[0]["clf_res"] == ""
    assert rows[0]["core_ns"] == ""
    assert float(rows[0]["ing_res"]) == pytest.approx(10.0, abs=0.01)
