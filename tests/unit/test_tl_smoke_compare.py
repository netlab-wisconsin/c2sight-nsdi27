"""Pin tl_smoke's comparator: the verdict rules, the frozen CSV columns, the
exit-status convention, and the mapping table's vocabulary.

Design: doc/specs/2026-09-08-tl-smoke-ds.zh.md sections 5.1-5.3, 7.2, 8.

The point of this test is that the three evidence layers stay separated and that
none of the pre-registered tolerances quietly moves.  A comparator that turned a
`none` row into a pass, or that stopped subtracting the ambient floor from a
count row (ds D4 rev 3: the floor is additive ambient, so it comes off EVERY
count row, not only the ones where the model says zero), would produce a table
that looks like a result and is not one.

No hardware, no root.  pytest only, stdlib only (tests/unit/README.md).
"""

import csv
import importlib.util
import json
import pathlib
import subprocess

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
SMOKE = REPO / "python/experiments/track_less_trace_sim/smoke"
MAPPING = SMOKE / "mapping.csv"
TL_SIM = REPO / "bin/tl_sim"


def _load(name):
    spec = importlib.util.spec_from_file_location("tlsmoke_" + name, SMOKE / f"{name}.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


cells = _load("cells")
cmp_mod = _load("compare")
reduce_mod = _load("reduce_measured")

# ---------------------------------------------------------------- fixtures --
# One near-home device cell per verdict the comparator can reach, plus the
# floor twin every zero-expectation row leans on.
MEAS_FIGS = {
    # cell: {figure: (S1 value, S0 value)}      -- per op, as the calib columns give them
    "A2": {"tor_ins_prq": (1.0, 0.0), "tor_occ_prq": (253.0, 0.0),
           "tor_ins_ipq": (0.20, 0.18), "tor_occ_ipq": (2.0, 2.0),
           "dir_lookup_snp": (0.90, 0.0), "dir_lookup_nosnp": (0.10, 0.0),
           "imc_writes": (0.05, 0.01), "dir_update": (0.02, 0.0),
           "llc_s": (0.0, 0.0), "llc_e": (0.0, 0.0), "llc_m": (0.0, 0.0), "llc_f": (0.0, 0.0),
           "osb_bcst": (1.0, 0.0), "snoops_sent_all": (1.0, 0.0), "snoop_resp_lnd": (0.0, 0.0),
           "req_rd_local": (1.0, 0.0), "req_rd_remote": (0.0, 0.0),
           "req_wr_local": (0.0, 0.0), "req_wr_remote": (0.0, 0.0),
           "hitme_lookup": (0.0, 0.0), "hitme_hit": (0.0, 0.0), "sf_h": (0.0, 0.0),
           "tor_ipq": (0.0, 1.0)},
    "A3": {},   # filled below: a copy of A2 with a broken directory count
    "A5": {},   # a copy of A2; its gates are the thing under test
    "F1": {"tor_ins_prq": (0.0, 0.0), "tor_occ_prq": (0.0, 0.0),
           "tor_ins_ipq": (0.06, 0.05), "tor_occ_ipq": (0.1, 0.1),
           "dir_lookup_snp": (0.0, 0.0), "dir_lookup_nosnp": (0.0, 0.0),
           "imc_writes": (0.02, 0.01), "dir_update": (0.0, 0.0),
           "llc_s": (0.0, 0.0), "llc_e": (0.0, 0.0), "llc_m": (0.0, 0.0), "llc_f": (0.0, 0.0),
           "osb_bcst": (0.05, 0.05), "snoops_sent_all": (0.0, 0.0), "snoop_resp_lnd": (0.0, 0.0),
           "req_rd_local": (0.0, 0.0), "req_rd_remote": (0.0, 0.0),
           "req_wr_local": (0.0, 0.0), "req_wr_remote": (0.0, 0.0),
           "hitme_lookup": (0.0, 0.0), "hitme_hit": (0.0, 0.0), "sf_h": (0.0, 0.0),
           "tor_ipq": (0.0, 0.0)},
}
MEAS_FIGS["A3"] = dict(MEAS_FIGS["A2"], dir_lookup_snp=(0.0, 0.0), dir_lookup_nosnp=(0.01, 0.0))
MEAS_FIGS["A5"] = dict(MEAS_FIGS["A2"])
# A6: the model books ONE iMC write; the machine reads 1.16 raw on a 0.02 floor.
# Raw it is outside 0.15; floor-corrected it is 1.14, inside.  (The itomwr_near
# flow books no iMC write, so MODEL_OVERRIDE below gives A6 the WOWrInvF shape.)
MEAS_FIGS["A6"] = dict(MEAS_FIGS["A2"], imc_writes=(1.16, 0.01), tor_ins_ipq=(0.20, 0.98))

GATES = {"A2": 1, "A3": 1, "A5": 0, "A6": 1, "F1": 1}     # A5's gate_clock is 0 -> every row invalid
E2E = {"A2": 540.0, "A3": 540.0, "A5": 485.0, "A6": 540.0, "F1": 120.0}


def write_measured(path, arms=("plain",), scale=1.0):
    by_id = cells.by_id()
    rows = []
    for cid, figs in MEAS_FIGS.items():
        c = by_id[cid]
        for arm in arms:
            for rep in (1, 2, 3):
                base = dict(cell_id=cid, corner=c["key"], block=c["block"], i_arm=arm,
                            dev_start_hint="", rep=rep, n_ops=16,
                            source_run="fixture", source_file="fixture")
                for site in cells.SITES:
                    sock = cells.site_socket(c, site)
                    for name, (v1, v0) in figs.items():
                        v = (v1 if sock == "S1" else v0) * (scale if arm == "evict" else 1.0)
                        rows.append(dict(base, site=site, socket=sock, cha="C15",
                                         figure=name, value=f"{v:.6g}", lo=f"{v:.6g}",
                                         hi=f"{v:.6g}"))
                for name, v in (("e2e_median_ns", E2E[cid]), ("e2e_ref_ns", E2E[cid]),
                                ("uncore_ghz", 2.3), ("gate_clock", GATES[cid]),
                                ("gate_cha", 1), ("gate_reject", 1)):
                    rows.append(dict(base, site="na", socket="na", cha="",
                                     figure=name, value=str(v), lo="", hi=""))
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=reduce_mod.FIELDS)
        w.writeheader()
        for r in rows:
            w.writerow(r)


MODEL = {                      # (site, metric, class) -> per-op value or ns
    ("req_cha", "tor_alloc.count", "PRQ"): 1.0,
    ("req_cha", "tor_residency.mean", "PRQ"): 120.0,
    ("other_cha", "tor_alloc.count", "IPQ"): 0.0,
    ("other_cha", "tor_residency.mean", "IPQ"): "",
    ("home_cha", "dir_lookup.count", ""): 1.0,
    ("home_cha", "dir_update.count", ""): 0.0,
    ("home_imc", "imc_read.count", ""): 1.0,
    ("home_imc", "imc_write.count", ""): 0.0,
    ("home_imc", "imc_write.count", "metadata"): 0.0,   # a cause row the run may or may not emit
    ("req_cha", "sf_lookup.count", ""): 1.0,
    ("req_cha", "sf_insert.count", ""): 1.0,
    ("req_cha", "sf_update.count", ""): 0.0,
    ("home_cha", "llc_lookup.count", ""): 1.0,
    ("req_cha", "llc_deposit.count", ""): 0.0,
    ("na", "access_latency.mean", "all"): 535.8,
}


MODEL_OVERRIDE = {                # per-cell departures from MODEL
    "A6": {("home_imc", "imc_write.count", ""): 1.0,
           ("other_cha", "tor_alloc.count", "IPQ"): 1.0},
}


def write_model(path):
    by_id = cells.by_id()
    rows = []
    for cid in ("A2", "A3", "A5", "A6"):
        c = by_id[cid]
        for (site, metric, cls), v in {**MODEL, **MODEL_OVERRIDE.get(cid, {})}.items():
            rows.append({"cell_id": cid, "corner": c["key"], "flow": c["flow"], "site": site,
                         "socket": "LS", "metric": metric, "class": cls,
                         "value": "" if v == "" else f"{v:.6g}", "issued": 64,
                         "window": "issue_drain", "source_run": "fixture"})
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["cell_id", "corner", "flow", "site", "socket",
                                          "metric", "class", "value", "issued", "window",
                                          "source_run"])
        w.writeheader()
        for r in rows:
            w.writerow(r)


def run_compare(tmp_path, arms=("plain",), scale=1.0, anchor_json=None):
    m, mm, out = tmp_path / "meas.csv", tmp_path / "model.csv", tmp_path / "out"
    write_measured(m, arms=arms, scale=scale)
    write_model(mm)
    argv = ["--measured", str(m), "--model", str(mm),
            "--out-dir", str(out), "--phase", "A", "--quiet",
            "--anchor-json", str(anchor_json if anchor_json else tmp_path / "no_anchor.json")]
    rc = cmp_mod.main(argv)
    rows = list(csv.DictReader(open(out / "compare.csv", newline="")))
    arm_rows = list(csv.DictReader(open(out / "arm_diff.csv", newline="")))
    verdict = json.load(open(out / "verdict.json"))
    return rc, rows, arm_rows, verdict, out


def pick(rows, cell, site, fig):
    for r in rows:
        if r["cell_id"] == cell and r["site"] == site and r["pmon_figure"] == fig:
            return r
    raise KeyError((cell, site, fig))


# ------------------------------------------------------------------- tests --
def test_frozen_columns_and_value_domains(tmp_path):
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path)
    with open(out / "compare.csv", newline="") as f:
        assert csv.reader(f).__next__() == cmp_mod.COMPARE_FIELDS
    with open(out / "arm_diff.csv", newline="") as f:
        assert csv.reader(f).__next__() == cmp_mod.ARM_FIELDS
    for r in rows:
        assert r["witness"] in ("pmon_hard", "pmon_rec", "none"), r
        assert r["verdict"] in ("pass", "fail", "ambiguous", "recorded", "unknown", "invalid"), r
        assert r["unit"] in ("per_op", "ns"), r
        assert r["source_clock_hz_model"] == "2400000000"
        assert r["source_clock_hz_measured"] == "2300000000"
        if r["measured_median"] == "" and r["verdict"] not in ("recorded",):
            assert r["gate_flags"], r          # ds 7.2: an empty value always carries a gate


def test_pass_fail_and_the_exit_status(tmp_path):
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path)
    assert pick(rows, "A2", "req_cha", "tor_ins_prq")["verdict"] == "pass"
    assert pick(rows, "A2", "req_cha", "ratio:tor_occ_prq/tor_ins_prq")["verdict"] == "pass"
    bad = pick(rows, "A3", "home_cha", "dir_lookup_snp+dir_lookup_nosnp")
    assert bad["verdict"] == "fail" and abs(float(bad["resid"]) - 0.99) < 1e-9
    assert rc == verdict["hard_comparisons_outside_tolerance"]
    assert rc == sum(1 for r in rows if r["witness"] == "pmon_hard" and r["verdict"] == "fail")
    assert rc == 1, [r for r in rows if r["verdict"] == "fail"]


def test_a_zero_expectation_row_is_judged_against_the_floor(tmp_path):
    """0.20 raw is outside the 0.15 tolerance; 0.20 - 0.06 of ambient is inside
    it.  ds section 5.3: `measured - floor <= 0.15` is the rule where the model
    says zero, and dropping the floor would turn this row into a false fail."""
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path)
    r = pick(rows, "A2", "other_cha", "tor_ins_ipq")
    assert r["model_value"] == "0"
    assert abs(float(r["measured_median"]) - 0.18) < 1e-9
    assert abs(float(r["floor"]) - 0.05) < 1e-9
    assert r["verdict"] == "pass", r
    assert abs(float(r["resid"]) + 0.13) < 1e-9


def test_the_floor_comes_off_every_count_row_not_only_zero_rows(tmp_path):
    """ds D4 rev 3.  A6's iMC write reads 1.16 raw against a model 1 -- outside
    0.15 -- but 0.02 of that is the ambient the floor twin reads on the same
    figure.  Ambient is additive whatever the model expects, so the residual is
    model - (measured - floor) = -0.14 and the row passes.  The rule that only
    subtracted the floor where the model said zero called this a fail
    (Phase A run smoke_20260908_0549, A5 imc_writes 1.20 / floor 0.09)."""
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path)
    r = pick(rows, "A6", "home_imc", "imc_writes")
    assert r["model_value"] == "1"
    assert abs(float(r["measured_median"]) - 1.16) < 1e-9
    assert abs(float(r["floor"]) - 0.02) < 1e-9
    assert r["verdict"] == "pass", r
    assert abs(float(r["resid"]) + 0.14) < 1e-9
    # the exit status still counts exactly the one real fail (A3's directory)
    assert rc == 1, [x for x in rows if x["verdict"] == "fail"]


def test_the_ambiguous_band_is_the_floors_own_spread_on_every_count_row():
    """ds section 5.3 (rev 3): |resid| <= 0.15 pass; 0.15 < |resid| <= 0.15 + eps
    ambiguous, eps = the floor twin's own rep range (min 0.05); above that fail.
    Symmetric in the model value -- the band exists because the floor is
    uncertain, not because the model said zero."""
    j = cmp_mod.judge
    assert j("count", "pmon_hard", 0.0, 0.18, 0.18, 0.18, 0.05, 0.05)[0] == "pass"
    assert j("count", "pmon_hard", 0.0, 0.23, 0.23, 0.23, 0.05, 0.05)[0] == "ambiguous"
    assert j("count", "pmon_hard", 0.0, 0.30, 0.30, 0.30, 0.05, 0.05)[0] == "fail"
    assert j("count", "pmon_hard", 1.0, 1.19, 1.19, 1.19, 0.02, 0.05)[0] == "ambiguous"
    assert j("count", "pmon_hard", 1.0, 1.36, 1.36, 1.36, 0.02, 0.05)[0] == "fail"
    assert j("count", "pmon_hard", 1.0, 0.88, 0.88, 0.88, 0.02, 0.05)[0] == "pass"
    # no floor twin at all: nothing is subtracted and there is no band
    assert j("count", "pmon_hard", 1.0, 1.16, 1.16, 1.16, None, None)[0] == "fail"
    # a rep spread over G7 is ambiguous before any of the above applies
    assert j("count", "pmon_hard", 1.0, 1.00, 0.80, 1.20, 0.02, 0.05)[0] == "ambiguous"


def test_model_expr_subtracts_the_shared_cause_imc_write():
    """ds D8 rev (2026-09-08): the CHA's IMC_WRITES_COUNT cannot see the far
    E/M fill's directory write, which the model books as an imc_write of cause
    `metadata`, so mapping row M10 compares `imc_write - imc_write@metadata`."""
    model = {("A9", "home_imc", "imc_write.count", ""): 1.0,
             ("A9", "home_imc", "imc_write.count", "metadata"): 1.0,
             ("A5", "home_imc", "imc_write.count", ""): 1.0}
    assert cmp_mod.model_expr(model, "A9", "home_imc", "imc_write-imc_write@metadata", "") == 0.0
    assert cmp_mod.model_expr(model, "A9", "home_imc", "imc_write@metadata", "") == 1.0
    assert cmp_mod.model_expr(model, "A9", "home_imc", "imc_write", "") == 1.0
    # a cause row the model never wrote is a measured zero when the metric itself exists...
    assert cmp_mod.model_expr(model, "A5", "home_imc", "imc_write-imc_write@metadata", "") == 1.0
    # ...but a metric the model never emitted makes the expression unknown, never 0
    assert cmp_mod.model_expr(model, "A5", "home_imc", "imc_write + imc_read", "") is None
    assert cmp_mod.model_expr(model, "A5", "home_imc", "imc_read@metadata", "") is None
    # the frozen mapping carries exactly that row
    rows = list(csv.DictReader(open(MAPPING, newline="")))
    m10 = [r for r in rows if r["row_id"] == "M10"]
    assert m10 and m10[0]["model_metric"] == "imc_write-imc_write@metadata" and m10[0]["witness"] == "pmon_hard"


def test_e4_reads_the_anchor_residuals_from_anchor_json(tmp_path):
    """ds E4 compares this run's latency residuals against the ones
    tl_anchor_test RECORDED, so the reference must be read from that run's
    anchor.json, never typed into the comparator."""
    anchor = tmp_path / "anchor.json"
    anchor.write_text(json.dumps({
        "schema_version": 1, "gate": 9, "anchors": [
            {"corner": "S1.S0_I.CXL_R-shared", "anchor": "pass",
             "e2e_resid_ns": -4.2, "r_req_resid_ns": 8.8, "r_home_model_ns": None,
             "e2e": "pass", "r_req": "pass", "r_home": "na"},
            {"corner": "S1.S0_I.CXL_R-owned", "anchor": "fail",
             "e2e_resid_ns": 60.0, "r_req_resid_ns": 9.0, "r_home_model_ns": None,
             "e2e": "fail", "r_req": "pass", "r_home": "na"}]}))
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path, anchor_json=anchor)
    e4 = verdict["expected_mismatches"]["E4"]
    assert set(e4["detail"]) == {"A3.e2e"}, e4
    assert abs(e4["detail"]["A3.e2e"]["anchor_resid"] - 60.0) < 1e-9
    assert e4["holds"] is False                       # this run's A3 e2e resid is -4.2
    assert verdict["anchor_source"]["path"].endswith("anchor.json")
    assert verdict["anchor_source"]["sha256"]
    # no anchor file -> E4 is not_run, never silently true
    (tmp_path / "b").mkdir()
    rc2, rows2, arm2, verdict2, out2 = run_compare(tmp_path / "b")
    assert verdict2["expected_mismatches"]["E4"]["holds"] == "not_run"
    assert verdict2["anchor_source"]["sha256"] is None


def test_a_broken_probe_gate_makes_the_whole_cell_invalid(tmp_path):
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path)
    hard = [r for r in rows if r["cell_id"] == "A5" and r["witness"] == "pmon_hard"]
    assert hard and all(r["verdict"] == "invalid" for r in hard), hard
    assert all("G2_gate_clock" in r["gate_flags"] for r in hard)
    assert verdict["cells"]["A5"]["gate_flags"], verdict["cells"]["A5"]


def test_a_row_with_no_pmon_counterpart_is_unknown_never_pass(tmp_path):
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path)
    none_rows = [r for r in rows if r["witness"] == "none"]
    assert none_rows
    assert all(r["verdict"] == "unknown" for r in none_rows)
    assert verdict["by_witness"]["none"]["pass"] == 0
    imc = pick(rows, "A2", "home_imc", "")
    assert imc["model_metric"] == "imc_read.count" and imc["witness"] == "none"


def test_recorded_rows_never_reach_a_verdict(tmp_path):
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path)
    rec = [r for r in rows if r["witness"] == "pmon_rec"]
    assert rec and all(r["verdict"] == "recorded" for r in rec)
    assert verdict["by_witness"]["pmon_rec"]["fail"] == 0


def test_floor_twin_and_host_controls_carry_no_model_verdict(tmp_path):
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path)
    f1 = [r for r in rows if r["cell_id"] == "F1" and r["model_metric"]]
    assert f1 and all(r["witness"] != "pmon_hard" for r in f1)
    assert all("no_model_side" in r["gate_flags"] for r in f1 if r["verdict"] == "recorded")


def test_arm_diff_pairs_plain_with_evict(tmp_path):
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path, arms=("plain", "evict"), scale=2.0)
    assert arm_rows, "the evict arm produced no differences"
    prq = [r for r in arm_rows if r["cell_id"] == "A2" and r["pmon_figure"] == "tor_ins_prq"]
    assert len(prq) == 1
    assert abs(float(prq[0]["plain_median"]) - 1.0) < 1e-9
    assert abs(float(prq[0]["evict_median"]) - 2.0) < 1e-9
    assert prq[0]["verdict"] == "fail"          # 1.0 apart, tolerance 0.15


def test_arm_diff_is_empty_when_only_one_arm_ran(tmp_path):
    rc, rows, arm_rows, verdict, out = run_compare(tmp_path)
    assert arm_rows == []


def test_tolerances_are_the_pre_registered_ones():
    assert cmp_mod.TOL_COUNT == 0.15
    assert cmp_mod.TOL_RESID_NS == 20.0
    assert cmp_mod.G7_COUNT == 0.30 and cmp_mod.G7_RESID_NS == 30.0
    assert cmp_mod.CLOCK_MODEL_HZ == 2400000000 and cmp_mod.CLOCK_MEAS_HZ == 2300000000


# ------------------------------------------------------------ mapping.csv ---
def test_mapping_columns_and_domains():
    rows = list(csv.DictReader(open(MAPPING, newline="")))
    assert rows
    assert len({r["row_id"] for r in rows}) == len(rows)
    for r in rows:
        assert r["witness"] in ("pmon_hard", "pmon_rec", "none"), r
        assert r["block"] in ("A", "C"), r
        assert r["site"] in cells.SITES + ("na",), r
        assert r["relation"] in ("count", "residency", "e2e", "record"), r
        assert r["unit"] in ("per_op", "ns"), r
        assert r["applies"] in ("all", "near", "far"), r
        assert r["model_socket"] in ("req", "home", "other", "na"), r
        assert r["note"], f"{r['row_id']} has no note saying what it is"
        if r["witness"] != "none":
            assert r["pmon_expr"], r
        if r["relation"] in ("count", "residency"):
            assert r["tol"], r


@pytest.mark.skipif(not TL_SIM.exists(), reason="bin/tl_sim is not built (run `make tl_sim`)")
def test_every_model_metric_is_one_tl_sim_actually_emits(tmp_path):
    out = tmp_path / "probe"
    subprocess.run([str(TL_SIM), "--profile",
                    "src/experiments/track_less_trace_sim/profiles/v1_dcoh",
                    "--trace-synth", "X 8 R 0x0 0x1000 8", "--policy", "c", "--home", "LS",
                    "--cache-bytes", "65536", "--rate", "1000000", "--out-dir", str(out)],
                   cwd=REPO, capture_output=True, text=True, check=True)
    emitted = {r["metric"] for r in csv.DictReader(open(out / "result.csv", newline=""))}
    for r in csv.DictReader(open(MAPPING, newline="")):
        if not r["model_metric"]:
            continue
        for _sign, part in cmp_mod._terms(r["model_metric"]):
            part = part.strip().split("@", 1)[0]
            name = part if "." in part else part + ".count"
            assert name in emitted, f"{r['row_id']}: tl_sim emits no metric {name}"
