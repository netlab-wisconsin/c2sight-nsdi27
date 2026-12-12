"""llc_counter_smoke: tables, reducer and runner dry run -- synthetic data only.

Design: doc/specs/2026-09-11-llc-counter-smoke-ds.zh.md (s5.3-s5.4, s6, s7).
Run by `PYTHONPATH=python python3 -m pytest tests/unit -q`.
No root, no rig, no MSR (tests/unit/README.md).
"""
import csv
import importlib.util
import pathlib
import re
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[2]
PKG = REPO / "python/experiments/llc_counter_smoke"
sys.path.insert(0, str(PKG))


def _load(name):
    spec = importlib.util.spec_from_file_location(name, PKG / f"{name}.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


P = _load("smoke_plan")
R = _load("smoke_read")


def _verdicts(tmp_path, name="run", **kw):
    s = R.reduce(R.fixture(tmp_path / name, **kw), write=True)
    return s, {(d["group"], d["slot"]): d for d in s["verdicts"]}


# ---- the tables ---------------------------------------------------------------
def test_tables_resolve():
    assert P.validate() == []


def test_every_slot_has_an_expectation_and_nothing_else_does():
    keys = set(P.all_slots_keys())
    assert set(P.EXPECT) == keys
    assert len(keys) == 4 * len(P.GROUPS) == 60


def test_row_set_and_amended_rows():
    assert list(P.ROWS) == ["W1", "W1b", "W2", "W3", "W4", "W5", "W6", "W7",
                            "W8", "W9", "W10", "W11", "W12", "W13", "W14"]
    assert len(P.cells(1)) == 15 * 15                     # A1
    assert P.arg_of("W9", "--hint") == "owned"            # A2
    assert (P.arg_of("W11", "--ws-bytes"), P.arg_of("W11", "--window-bytes"),
            P.arg_of("W11", "--loops")) == ("1M", "1M", "1")   # A3
    assert P.ROWS["W11"].band == (("cas_wr", None, 0.1),)      # A4
    assert P.ROWS["W1b"].band == ()                            # A1: no band
    # A10: a 4 MiB window over the 64 MiB allocation runs 64 passes
    # (4.19 M ops, the Arm 0 / Arm B calibration); W1b's 64 MiB window runs 4.
    for r in ("W1", "W2", "W9", "W12"):
        assert P.arg_of(r, "--loops") == "64" and P.device_ops(r) == 4194304
    assert P.arg_of("W1b", "--loops") == "4" and P.device_ops("W1b") == 4194304
    assert P.device_ops("W11") == 16384                        # A3: one pass
    # A11: the "every read misses" rows are 1 GiB; NT keeps 256 MiB
    for r in ("W4", "W5", "W13", "W14"):
        assert P.arg_of(r, "--ws-bytes") == "1G"
    assert P.arg_of("W7", "--ws-bytes") == "256M"
    assert len(P.AMENDMENTS) == 13
    # A12: the scrub is a clean host read with no instrument and no CSV row
    sc = P.scrub_argv("bin/bw_run", "BDF")
    assert "--pmon-group" not in sc and "--imc" not in sc and "--csv" not in sc
    assert P.hugepages_needed(["W1"])[1] >= 128          # the scrub's 256 MiB
    assert P.AMENDMENTS[-1].startswith("A13")
    # canaries first inside every row (ds s4)
    for r in P.ROWS:
        gs = [g for row, g in P.cells(1) if row == r]
        assert gs[:3] == list(P.CANARY_GROUPS)


def test_c_tables_agree_with_the_python_tables():
    """The group ids, group names and slot names are the C table's; a rename
    on either side must fail here, not in a run."""
    h = (REPO / "include/bandwidth/bw_pmon.h").read_text()
    c = (REPO / "src/bandwidth/bw_pmon.c").read_text()
    ids = {m.group(1): int(m.group(2)) for m in
           re.finditer(r"(BW_PMON_\w+)\s*=\s*(\d+)\s*,", h)}
    names = {m.group(1): m.group(2) for m in
             re.finditer(r"\[(BW_PMON_\w+)\]\s*=\s*\"(\w+)\"", c)}
    by_id = {ids[k]: v for k, v in names.items() if k in ids}
    assert ids["BW_PMON_NGROUPS"] == 129
    for g in P.GROUPS:
        assert by_id.get(g) == P.group_name(g), g
        for s in P.slots_of(g):
            assert '{ "%s",' % s.name in c, s.name


def test_case_names_round_trip():
    for r, g in P.cells(1) + P.cells(2):
        for rep in (1, 2, 3):
            assert P.parse_case(P.case_name(r, g, rep)) == (r, g, rep)
    assert P.parse_case("device.rd_nc.dram_s1.cold") is None


def test_hugepages_cover_the_largest_buffer_per_node():
    need = P.hugepages_needed(P.ROWS)
    assert need[1] >= 128 and need[0] >= 128             # 256 MiB each


# ---- the verdict rules (ds s5.4) ------------------------------------------------
def test_alive_dead_ambient_unexplained(tmp_path):
    over = {("W4", 119, "llc_drd_any"): 1.0,
            ("W3", 119, "llc_rfo_any"): 1.0, ("W5", 119, "llc_rfo_any"): 0.3}
    for r in P.ROWS:
        over[(r, 125, "misc2_gt1_akc")] = (0.005, 50000.0)
    s, v = _verdicts(tmp_path, over=over)
    assert v[(119, "llc_drd_any")]["verdict"] == "alive"
    assert v[(119, "llc_crd_any")]["verdict"] == "dead"
    assert v[(125, "misc2_gt1_akc")]["verdict"] == "ambient_only"
    assert v[(119, "llc_rfo_any")]["verdict"] == "unexplained"
    assert ("W5", 119) in {(d["row"], d["group"]) for d in s["repeat"]}
    assert s["judged"] == 60


def test_negative_row_above_limit_is_not_alive(tmp_path):
    s, v = _verdicts(tmp_path, over={("W4", 119, "llc_drd_any"): 1.0,
                                     ("W1", 119, "llc_drd_any"): 0.4})
    assert v[(119, "llc_drd_any")]["verdict"] == "unexplained"
    assert v[(119, "llc_drd_any")]["negative_row"] == "W1"


def test_no_positive_row_cannot_be_alive(tmp_path):
    s, v = _verdicts(tmp_path, over={("W3", 125, "misc2_rmw_llc_cv"): 1.0})
    d = v[(125, "misc2_rmw_llc_cv")]
    assert d["verdict"] == "unexplained" and "no positive row" in d["note"]
    assert d["positive_row"] == "" and d["positive_per_op"] == ""   # empty, not 0


def test_sum_rule_failure_marks_the_group_and_asks_for_repeats(tmp_path):
    s, v = _verdicts(tmp_path, over={("W3", 117, "llc_wr_any"): 1.0,
                                     ("W3", 117, "llc_wr_miss"): 0.5})
    for slot in ("llc_wr_any", "llc_wr_miss", "llc_wr_m", "llc_wr_es"):
        assert v[(117, slot)]["sum_rule"] == "fail"
    assert ("W3", 117) in {(d["row"], d["group"]) for d in s["repeat"]}


def test_family_positive_is_a_sum(tmp_path):
    s, v = _verdicts(tmp_path, over={("W4", 121, "llc_vic_e"): 0.6,
                                     ("W14", 121, "llc_vic_e"): 0.3,
                                     ("W14", 121, "llc_vic_s"): 0.3,
                                     ("W4", 121, "llc_vic_all"): 0.6,
                                     ("W14", 121, "llc_vic_all"): 0.6})
    assert v[(121, "llc_vic_e")]["verdict"] == "alive"
    assert v[(121, "llc_vic_s")]["verdict"] == "alive"
    assert v[(121, "llc_vic_e")]["positive_row"].endswith("(sum)")


def test_device_source_bit_is_positive_only_where_it_fires(tmp_path):
    s, v = _verdicts(tmp_path, over={("W1", 118, "llc_wr_rnosnp"): 1.0,
                                     ("W3", 118, "llc_wr_local"): 1.0})
    assert v[(118, "llc_wr_rnosnp")]["verdict"] == "alive"
    assert v[(118, "llc_wr_local")]["verdict"] == "alive"


def test_failed_canary_voids_the_row(tmp_path):
    over = {("W1", 3, "LLC_LOOKUP.LLC_M"): 0.2,
            ("W1", 119, "llc_drd_any"): 5.0,        # would fail the negative
            ("W4", 119, "llc_drd_any"): 1.0}
    s, v = _verdicts(tmp_path, over=over)
    assert "W1" in s["void"]
    # W1 is gone, so its negative is MISSING, which is not a pass either
    assert v[(119, "llc_drd_any")]["verdict"] == "unexplained"
    assert "negative W1 missing" in v[(119, "llc_drd_any")]["note"]


def test_ops_band_gates_the_cell(tmp_path):
    s, v = _verdicts(tmp_path, over={("W4", 119, "llc_drd_any"): 1.0},
                     cas={"W4": (0.5, 0.0)})                 # W4 band [0.9,1.2]
    assert v[(119, "llc_drd_any")]["verdict"] == "unexplained"
    assert "positive W4 missing" in v[(119, "llc_drd_any")]["note"]


def test_hugetlb_fallback_and_frozen_uncore_gate(tmp_path):
    base = R.fixture(tmp_path / "g", over={("W4", 119, "llc_drd_any"): 1.0})
    rows = list(csv.DictReader(open(base / "smoke.csv")))
    for r in rows:
        if r["case"] == "W4_119":
            r["notes"] = r["notes"].replace("hugetlb=1", "hugetlb=0")
        if r["case"] == "W6_119":
            r["notes"] = re.sub(r"(pm_\w+(?:_idle)?)=[-0-9.]+", r"\1=0",
                                r["notes"])
    with open(base / "smoke.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=R.BW_CSV_HEADER)
        w.writeheader()
        w.writerows(rows)
    cells, _ = R.load_cells(base)
    by = {c["case"]: c for c in cells}
    assert not by["W4_119"]["gate_ops"] and "hugetlb=0" in by["W4_119"]["gate_why"]
    assert "pmon_all_zero" in by["W6_119"]["gate_why"]


def test_verdict_schema_is_frozen(tmp_path):
    _verdicts(tmp_path)
    hdr = (tmp_path / "run" / "verdict.csv").read_text().splitlines()[0]
    assert hdr == ("event,umask,xtra,group,slot,positive_row,positive_per_op,"
                   "negative_row,negative_per_op,max_row,max_per_op,"
                   "idle_raw_max,gate_ops_ok,sum_rule,verdict,note")


def test_unknown_case_is_an_error(tmp_path):
    base = R.fixture(tmp_path / "u")
    with open(base / "smoke.csv", "a", newline="") as f:
        f.write("W1_999" + "," * (len(R.BW_CSV_HEADER) - 1) + "\n")
    try:
        R.load_cells(base)
    except SystemExit as e:
        assert "no table entry" in str(e)
    else:
        raise AssertionError("an unknown group was skipped silently")


# ---- the programs -------------------------------------------------------------
def test_selftest_passes():
    r = subprocess.run([sys.executable, str(PKG / "smoke_read.py"),
                        "--selftest"], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr


def test_runner_dry_run_prints_every_cell():
    r = subprocess.run([sys.executable, str(PKG / "run_smoke.py"), "--dry-run",
                        "--base", "/tmp/llc_smoke_dry"],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    cmds = [ln for ln in r.stdout.splitlines() if ln.endswith("smoke.csv")]
    assert len(cmds) == 225
    assert all("--hp 2M --imc --pmon-group" in c for c in cmds)
    w11 = [c for c in cmds if "--case W11_" in c]
    assert w11 and all("--loops 1" in c and "--ws-bytes 1M" in c for c in w11)


def test_runner_refuses_tier2_without_the_override():
    r = subprocess.run([sys.executable, str(PKG / "run_smoke.py"), "--tier",
                        "2", "--dry-run"], capture_output=True, text=True)
    assert r.returncode != 0 and "A9" in r.stderr
