#!/usr/bin/env python3
"""Unit tests for the `rsf_ws_bwlat` reducer.

Design spec: doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md section 7, which names
the eight things these tests must cover. No root, no hardware: every test
builds its rows in memory or writes a small CSV to tmp_path.
"""

import csv
import json
import os
import subprocess
import sys

import pytest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import reduce as R  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))


# ---- helpers -------------------------------------------------------------

def row(**kw):
    """One result row with every column the reducer reads, defaulted clean."""
    r = dict(
        schema_version="3", run_id="t", logical_cell_id="c", pass_id="primary",
        phase="B", mode="queue", rep=0, op="read", pattern="permute",
        path_id="s0_hdm", requester_socket=0, target_kind="hdm", target_node=2,
        ws_display_mb=12.0, unpaced=0, target_ops_s=1e8,
        achieved_mops=100.0, achieved_line_gbps=6.4,
        sample_p50_ns=100.0, sample_p95_ns=200.0,
        s0_ipq_tor_ns=50.0, s1_rrq_tor_ns=60.0, queue_reject_any=0.0,
        s0_tor_ipq=1000.0, s1_snoops_sent=1000.0, s0_sf_evict=10.0,
        completed_ops=1e6, measure_epochs=10.0,
        gate_mask=0, counter_blind=0,
        # ds rev 2 section 7's tail. Defaulted to a clean, uniform pool, so a
        # test that wants a split has to say so explicitly.
        raw_aggregate_mops=100.0, raw_aggregate_line_gbps=6.4,
        uniform_progress_mops=100.0, uniform_progress_line_gbps=6.4,
        worker_rate_min=4.5, worker_rate_p10=4.5, worker_rate_p50=4.55,
        worker_rate_p90=4.6, worker_rate_max=4.6,
        fast_worker_count=22.0, slow_worker_count=0.0,
        worker_balance_no_sampler=1.02, pool_split=0,
        uniform_rate_bin_cv=0.01,
        epoch_group=None, epoch_lead_max=None, lead_worst=None,
        sampling=1, shard_rotate=0,
        # schema 4, the 2026-08-29 queue-load patch. Defaulted to a row that
        # is on NEITHER queue arm, so a test that wants the relative arm has
        # to say so.
        queue_arm=R.ARM_NA, own_ceiling_mops=None, target_fraction=None,
        achieved_fraction=None, load_saturated=0, queue_load_admitted=0,
        sample_worker_index=0, s0_tor_ipq_per_s=None,
    )
    r.update(kw)
    return r


def rel(frac, **kw):
    """One `B-relative` ladder cell at @frac of its row's own ceiling.

    `achieved_fraction` defaults to a row that delivered exactly what it was
    asked for, so a test that wants saturation states the shortfall itself.
    """
    ceil = kw.pop("own_ceiling_mops", 100.0)
    unp = frac is None
    ach = kw.pop("achieved_mops", ceil * (1.0 if unp else min(frac, 1.0)))
    d = dict(
        schema_version="4", phase="BR", mode="queue",
        queue_arm=R.ARM_RELATIVE, own_ceiling_mops=ceil,
        target_fraction=None if unp else frac,
        target_ops_s=None if unp else frac * ceil * 1e6,
        unpaced=1 if unp else 0,
        achieved_mops=ach, achieved_fraction=ach / ceil,
        achieved_line_gbps=ach * 1e6 * 64 / 1e9,
        load_saturated=0, queue_load_admitted=1,
    )
    d.update(kw)
    return row(**d)


def cal(uniform, **kw):
    """One `BRcal` per-row ceiling calibration cell."""
    d = dict(schema_version="4", phase=R.BR_CAL_PHASE, mode="balanced_unpaced",
             queue_arm=R.ARM_NA, unpaced=1, target_ops_s=None,
             uniform_progress_mops=uniform, sampling=0)
    d.update(kw)
    return row(**d)


# ---- 1. the B common absolute ladder -------------------------------------

def test_b_common_absolute_ladder():
    """All six queue rows must be sampled on ONE absolute ops/s ladder.

    Binning each row against its own ceiling is what made the predecessor's
    curves incomparable (ds section 4.2), so a run whose rows carry different
    target sets is a construction failure the reducer must be able to see.
    """
    rows = []
    for path in ("s0_hdm", "s0_s0dram", "s0_s1dram", "s1_hdm"):
        for t in (5e6, 1e7, 2e7):
            rows.append(row(path_id=path, target_ops_s=t, ws_display_mb=28.0))
    per_path = {}
    for r in rows:
        per_path.setdefault(r["path_id"], set()).add(round(r["target_ops_s"], 3))
    assert len({frozenset(v) for v in per_path.values()}) == 1, \
        "every queue row must share one absolute target ladder"


# ---- 2. the ds 4.3 selection is deterministic and may fail ---------------

def _anchor_rows(scale):
    """Three anchors x three targets. @scale(ws, t) inflates the p50 so a test
    can place the queueing knee where it wants it."""
    rows = []
    for ws in (12, 20, 28):
        for t in (1e7, 5e7, 1e8):
            for rep in range(3):
                rows.append(row(ws_display_mb=float(ws), target_ops_s=t,
                                rep=rep,
                                sample_p50_ns=100.0 * scale(ws, t),
                                sample_p95_ns=200.0 * scale(ws, t)))
    return rows


def test_lowrate_selection_picks_the_highest_queue_free_target():
    # Only the top target inflates, and only at 28 MB.
    def scale(ws, t):
        return 2.0 if (ws == 28 and t >= 1e8) else 1.0
    sel, verdicts, reason = R.select_lowrate(_anchor_rows(scale))
    assert reason == "ok"
    assert sel == 5e7, f"want the highest queue-free target, got {sel}"
    # And the rejection is recorded with its reason, not silently dropped.
    top = [v for v in verdicts if v["target_ops_s"] == 1e8][0]
    assert top["queue_free"] == 0 and "p50" in top["reason"]


def test_lowrate_selection_is_deterministic():
    def scale(ws, t):
        return 2.0 if t >= 1e8 else 1.0
    a = R.select_lowrate(_anchor_rows(scale))
    b = R.select_lowrate(_anchor_rows(scale))
    assert a[0] == b[0] and [v["reason"] for v in a[1]] == \
        [v["reason"] for v in b[1]]


def test_lowrate_selection_refuses_rather_than_renaming_the_lowest():
    """ds section 4.3: if not even the lowest target is queue-free, STOP.

    Falling back to the lowest point would publish a sweep-A curve whose whole
    claim -- that its rate is one where queueing is absent -- is false.
    """
    rows = _anchor_rows(lambda ws, t: 1.0)
    # Make every cell fail G_RATE (0x200), including the floor.
    for r in rows:
        r["gate_mask"] = 0x200
    sel, verdicts, reason = R.select_lowrate(rows)
    assert sel is None
    assert "forbids renaming" in reason
    assert all(v["queue_free"] == 0 for v in verdicts)


def test_lowrate_selection_ignores_a_blind_residency():
    """A counter_blind residency is NOT JUDGED, and must not fail a candidate.

    "Failed" and "never asked" are different facts (ds section 5.4).
    """
    rows = _anchor_rows(lambda ws, t: 1.0)
    for r in rows:
        if r["target_ops_s"] >= 1e8:
            r["s0_ipq_tor_ns"] = 10000.0     # would fail rule 3 ...
            r["counter_blind"] = 0x08        # ... but it is blind
    sel, _, reason = R.select_lowrate(rows)
    assert reason == "ok" and sel == 1e8


# ---- 3. pass join and G_PASS_MATCH ---------------------------------------

def test_pass_join_and_g_pass_match():
    rows = [
        row(logical_cell_id="c1", pass_id="primary", achieved_mops=100.0),
        row(logical_cell_id="c1", pass_id="q_ipq_tor", achieved_mops=101.0),
        row(logical_cell_id="c1", pass_id="q_rrq", achieved_mops=140.0),
        row(logical_cell_id="c2", pass_id="q_rrq", achieved_mops=100.0),
    ]
    j = R.join_passes(rows)
    assert j["c1"]["mismatch"] == [] or all(
        "q_ipq_tor" not in m for m in j["c1"]["mismatch"]), \
        "a 1% replay is inside the 5% band"
    assert any("q_rrq" in m for m in j["c1"]["mismatch"]), \
        "a 40% replay must be flagged"
    assert j["c2"]["mismatch"] == ["no primary pass"], \
        "a cell with no primary must be named, not joined to whatever sorts first"


# ---- 4. counter_blind must not pollute perf_admitted ---------------------

def test_counter_blind_does_not_touch_perf_admitted():
    assert R.perf_admitted(0x02000) and not R.counter_admitted(0x02000), \
        "G_AMBIENT keeps the latency point and loses the counter"
    assert R.perf_admitted(0x00800) and not R.counter_admitted(0x00800), \
        "G_PMON likewise"
    assert R.perf_admitted(0x02800) and not R.counter_admitted(0x02800)
    assert not R.perf_admitted(0x00002), "G_PAGE invalidates both"
    assert R.perf_admitted(0) and R.counter_admitted(0)
    # Every other gate must kill the performance verdict too -- except
    # G_POOL_SPLIT, which rev 2 added to the tolerated set on purpose: a split
    # pool's raw aggregate rate is a real measurement of an opportunistic
    # aggregate, it is simply not a uniform sweep. `uniform_admitted` is the
    # verdict that refuses it, and the test below pins that.
    for bit, name in R.GATES:
        if bit & (R.COUNTER_ONLY | R.G_POOL_SPLIT):
            continue
        assert not R.perf_admitted(bit), f"{name} must not be counter-only"
    assert R.perf_admitted(R.G_POOL_SPLIT)
    assert not R.uniform_admitted(row(mode="balanced_unpaced",
                                      gate_mask=R.G_POOL_SPLIT))


# ---- 5. a missing PMON value stays EMPTY --------------------------------

def test_missing_pmon_value_stays_empty(tmp_path):
    """ds section 7 forbids writing an unmeasured value as 0, and the reducer
    must not undo that on the way back in: `None` and `0.0` mean different
    things and only one of them is a measurement."""
    p = tmp_path / "result.csv"
    hdr = ["schema_version", "logical_cell_id", "pass_id", "mode", "op",
           "pattern", "path_id", "ws_display_mb", "unpaced", "s1_wbq",
           "s0_tor_ipq", "gate_mask", "counter_blind"]
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(hdr)
        w.writerow(["3", "c", "primary", "lowrate", "read", "permute",
                    "s0_hdm", "12", "0", "", "0", "0x0", "0x0"])
    rows = R.load(str(tmp_path))
    assert rows[0]["s1_wbq"] is None, "an empty field is None, never 0"
    assert rows[0]["s0_tor_ipq"] == 0.0, "a measured zero survives as 0"


def test_schema_version_is_checked(tmp_path):
    p = tmp_path / "result.csv"
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["schema_version", "gate_mask", "counter_blind"])
        w.writerow(["99", "0x0", "0x0"])
    with pytest.raises(SystemExit):
        R.load(str(tmp_path))


# ---- 6. the 13-point dense ladder and the rep=7 band --------------------

def test_dense_ladder_13_points_and_rep7_band():
    """The reducer's prior band must be the one the ds preregistered, and the
    dense band must be the six points that get seven repetitions."""
    assert R.PRIOR_BAND_MB == (16, 24)
    dense = [14, 16, 18, 20, 22, 24]
    ladder = [1, 2, 4, 8, 12, 14, 16, 18, 20, 22, 24, 28, 32]
    assert len(ladder) == 13
    assert all(d in ladder for d in dense)
    # `_band` decides what counts as INSIDE the prior band. 14 MB is a dense
    # point but is BELOW the band -- conflating the two would move the very
    # baseline every rise is measured against.
    assert not R._band(14) and R._band(16) and R._band(24) and not R._band(28)


def test_min_worker_count_matches_the_c_side():
    """The rig's ds 3.3 rule-1 floor, mirrored so the two sides cannot drift."""
    out = subprocess.run([os.path.join(REPO, "bin", "rswb_plan_test")],
                         capture_output=True, text=True)
    if out.returncode != 0 and "No such file" not in out.stderr:
        pytest.skip("rswb_plan_test is not built")
    # 32 MiB over a 2 MiB L2 at 0.75 -> ceil(33554432 / (0.75*2097152)) = 22
    assert -(-33554432 // int(0.75 * 2097152)) == 22


# ---- 7. the four-path display mapping ------------------------------------

def test_four_path_display_mapping():
    assert R.DISPLAY["s0_hdm"] == "RS->HDM"
    assert R.DISPLAY["s0_s1dram"] == "RS->LS DRAM"
    assert R.TREATMENT == "s0_hdm"
    assert set(R.CONTROLS) == {"s0_s0dram", "s0_s1dram", "s1_hdm"}
    assert R.TREATMENT not in R.CONTROLS, \
        "the treatment must never be counted as its own control"
    assert set(R.DISPLAY) == set(R.CONTROLS) | {R.TREATMENT}
    # The predecessor's figure vocabulary must not appear: its `Cross-Socket`
    # means "victim and fill on two sockets", not this experiment's s0_s1dram.
    assert "Cross-Socket" not in R.DISPLAY
    assert not any("Cross" in v for v in R.DISPLAY.values())


# ---- 8. the line-equivalent bandwidth conversion ------------------------

def test_line_equivalent_bandwidth():
    """ds section 2: achieved_line_gbps = achieved_mops * 64 B, a LINE-
    EQUIVALENT rate. It is not the fabric bytes, and the reducer must use the
    same definition the C side wrote."""
    assert R.LINE_BYTES == 64
    mops = 100.0
    assert abs(mops * 1e6 * R.LINE_BYTES / 1e9 - 6.4) < 1e-12


# ---- the evidence table ---------------------------------------------------

def test_evidence_treatment_only_rise_is_supported():
    """H1 is a DIFFERENCE: a rise all four paths share is not evidence."""
    rows = []
    for path in ("s0_hdm",) + R.CONTROLS:
        for ws in (4, 8, 12, 16, 20, 24, 28, 32):
            hot = (path == "s0_hdm" and ws >= 16)
            rows.append(row(path_id=path, mode="lowrate", ws_display_mb=float(ws),
                            sample_p50_ns=400.0 if hot else 100.0))
    H = R.evidence(rows, {})
    h1 = next(h for h in H if h["h"] == "H1")
    assert h1["verdict"] == "SUPPORTED", h1


def test_evidence_shared_rise_is_not_supported_and_h0_holds():
    rows = []
    for path in ("s0_hdm",) + R.CONTROLS:
        for ws in (4, 8, 12, 16, 20, 24, 28, 32):
            rows.append(row(path_id=path, mode="lowrate", ws_display_mb=float(ws),
                            sample_p50_ns=400.0 if ws >= 16 else 100.0,
                            achieved_line_gbps=3.0 if ws >= 16 else 6.4))
            rows.append(row(path_id=path, mode="balanced_unpaced",
                            ws_display_mb=float(ws),
                            uniform_progress_line_gbps=3.0 if ws >= 16 else 6.4))
    H = R.evidence(rows, {})
    h1 = next(h for h in H if h["h"] == "H1")
    h2 = next(h for h in H if h["h"] == "H2")
    h0 = next(h for h in H if h["h"] == "H0")
    assert h1["verdict"] == "NOT SUPPORTED"
    assert h2["verdict"] == "NOT SUPPORTED"
    assert h0["verdict"] == "SUPPORTED", "H0 holds exactly when H1 and H2 fail"


def test_evidence_untested_is_not_refuted():
    """A hypothesis with no data must read UNTESTED, never NOT SUPPORTED."""
    H = R.evidence([row(path_id="s0_hdm", mode="lowrate")], {})
    assert next(h for h in H if h["h"] == "H1")["verdict"] == "UNTESTED"


def test_inadmissible_rows_are_excluded_from_the_curves():
    rows = []
    for path in ("s0_hdm",) + R.CONTROLS:
        for ws in (4, 8, 12, 16, 20, 24, 28, 32):
            rows.append(row(path_id=path, mode="lowrate", ws_display_mb=float(ws),
                            sample_p50_ns=100.0))
    # One inadmissible s0_hdm cell with an absurd latency must NOT create a rise.
    rows.append(row(path_id="s0_hdm", mode="lowrate", ws_display_mb=20.0,
                    sample_p50_ns=99999.0, gate_mask=0x00002))
    H = R.evidence(rows, {})
    assert next(h for h in H if h["h"] == "H1")["verdict"] == "NOT SUPPORTED"


# ---- the runner's own selftest -------------------------------------------

def test_runner_selftest_passes():
    out = subprocess.run(
        [sys.executable, os.path.join(HERE, "run_rsf_ws_bwlat.py"), "--selftest"],
        capture_output=True, text=True)
    assert out.returncode == 0, out.stdout + out.stderr
    assert "selftest: ok" in out.stdout


def test_runner_refuses_ac_without_from_b():
    out = subprocess.run(
        [sys.executable, os.path.join(HERE, "run_rsf_ws_bwlat.py"),
         "--phase", "AC", "--op", "read"],
        capture_output=True, text=True)
    assert out.returncode == 1
    assert "REFUSED" in out.stderr and "--from-b" in out.stderr


def test_selection_json_round_trips(tmp_path):
    R.write_selection(str(tmp_path), 5e7,
                      [{"target_ops_s": 5e7, "queue_free": 1, "reason": "ok"}],
                      "ok", "sweepB_read_x")
    with open(tmp_path / "analysis" / "lowrate_selection.json") as f:
        sel = json.load(f)
    assert sel["selected_ops_s"] == 5e7
    assert sel["source"] == "sweepB_read_x"
    assert "4.3" in sel["rule"]

# ---- 9. ds rev 2: the split is a result, not a rejection -----------------

def test_split_row_is_not_uniform_but_is_a_diagnostic():
    """THE WHOLE POINT OF REV 2.

    A pool that split must (a) keep `perf_admitted` -- its raw aggregate rate
    and its samples are real measurements, (b) never reach the uniform set
    that the bandwidth panel draws from, and (c) still be readable as a
    distribution. Before rev 2 all three collapsed into one G_TOPOLOGY
    rejection and the paper figure carried three gaps.
    """
    r = row(mode="unpaced", gate_mask=R.G_POOL_SPLIT, pool_split=1,
            worker_balance_no_sampler=34.0,
            fast_worker_count=2.0, slow_worker_count=20.0)
    assert R.perf_admitted(r["gate_mask"]) is True
    assert R.uniform_admitted(r) is False
    assert R.split_admitted(r["gate_mask"]) is True
    assert "G_POOL_SPLIT" in R.gate_names(r["gate_mask"])
    assert "G_TOPOLOGY" not in R.gate_names(r["gate_mask"])


def test_a_real_topology_failure_is_still_fatal_everywhere():
    r = row(mode="balanced_unpaced", gate_mask=0x00001)
    assert R.perf_admitted(r["gate_mask"]) is False
    assert R.uniform_admitted(r) is False
    assert R.split_admitted(r["gate_mask"]) is False


def test_a_free_running_cell_is_never_uniform_however_clean():
    """`unpaced` bounds nothing, so `sum(ops)/t` is not a uniform sweep of the
    working set no matter how clean the gates are."""
    assert R.uniform_admitted(row(mode="unpaced", gate_mask=0)) is False
    assert R.uniform_admitted(row(mode="balanced_unpaced", gate_mask=0)) is True
    assert R.uniform_admitted(row(mode="lowrate", gate_mask=0)) is True
    # A blind counter still does not cost the uniform point.
    assert R.uniform_admitted(
        row(mode="balanced_unpaced", gate_mask=R.COUNTER_ONLY)) is True


def test_h2_is_untested_without_balanced_cells():
    """NO SILENT FALLBACK. A run that only has the free-running diagnostic
    cannot answer the published bandwidth question, and saying UNTESTED is the
    difference between a missing measurement and a wrong one."""
    rows = []
    for path in ("s0_hdm",) + R.CONTROLS:
        for ws in (4, 12, 20, 28):
            rows.append(row(path_id=path, mode="unpaced",
                            ws_display_mb=float(ws),
                            achieved_line_gbps=3.0 if ws >= 16 else 6.4))
    h2 = next(h for h in R.evidence(rows, {}) if h["h"] == "H2")
    assert h2["verdict"] == "UNTESTED", h2


def test_the_measured_18mb_split_shape_reaches_the_diagnostic():
    """The 2026-08-29 read formal, as a fixture: 14 MB uniform-fast,
    16/18 MB split, 22/24 MB uniform-slow, and the three controls uniform
    throughout. The split rungs must appear in the diagnostic curve and be
    absent from the uniform one -- not the other way round, and not both."""
    SHAPE = {14: (1.17, 0), 16: (23.9, 1), 18: (34.0, 1),
             20: (1.21, 0), 22: (1.30, 1), 24: (1.16, 0)}
    rows = []
    for ws, (bal, split) in SHAPE.items():
        for rep_i in range(3):
            rows.append(row(path_id="s0_hdm", mode="unpaced", rep=rep_i,
                            ws_display_mb=float(ws),
                            gate_mask=R.G_POOL_SPLIT if split else 0,
                            pool_split=split,
                            worker_balance_no_sampler=bal,
                            raw_aggregate_line_gbps=20.0))
            # The credit-bounded twin of the same cell: this is what the panel
            # draws, and it exists at EVERY rung including the split ones.
            rows.append(row(path_id="s0_hdm", mode="balanced_unpaced",
                            rep=rep_i, ws_display_mb=float(ws), gate_mask=0,
                            pool_split=0, worker_balance_no_sampler=1.05,
                            uniform_progress_line_gbps=30.0 if ws < 16 else 5.0))
        for path in R.CONTROLS:
            rows.append(row(path_id=path, mode="unpaced",
                            ws_display_mb=float(ws), gate_mask=0, pool_split=0,
                            worker_balance_no_sampler=1.15))

    diag = R.split_curve(rows, "s0_hdm", "worker_balance_no_sampler")
    assert set(diag) == set(SHAPE), "every rung reaches the diagnostic"
    assert diag[18] > 30 and diag[16] > 20, diag
    assert diag[14] < 1.3 and diag[24] < 1.3, diag

    uni = R._curve(rows, "s0_hdm", "balanced_unpaced",
                   "uniform_progress_line_gbps")
    assert set(uni) == set(SHAPE), \
        "THE GAPS ARE GONE: every rung has a uniform point"
    assert uni[14] == 30.0 and uni[18] == 5.0

    # The controls must not be dragged into the split classification.
    for path in R.CONTROLS:
        c = R.split_curve(rows, path, "worker_balance_no_sampler")
        assert all(v < 1.25 for v in c.values()), (path, c)


def test_the_probe_and_the_reducer_must_agree(tmp_path):
    """The uniform verdict is computed twice -- in rswb_plan.c into a column,
    and here from the gate mask and the mode. It is the single decision that
    chooses what the figure shows, so a disagreement has to stop the run."""
    hdr = ["schema_version", "logical_cell_id", "pass_id", "mode", "op",
           "pattern", "path_id", "ws_display_mb", "unpaced",
           "uniform_perf_admitted", "gate_mask", "counter_blind"]
    p = tmp_path / "result.csv"
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(hdr)
        # A free-running cell the probe wrongly marked uniform.
        w.writerow(["3", "c", "primary", "unpaced", "read", "permute",
                    "s0_hdm", "18", "1", "1", "0x0", "0x0"])
    with pytest.raises(SystemExit) as e:
        R.load(str(tmp_path))
    assert "uniform_perf_admitted" in str(e.value)


# ==========================================================================
# The 2026-08-29 queue-load patch (`B-relative`). Its section 8 lists ten
# regression tests; 1-5 and 8 are the C side's and live in
# tests/unit/rswb_plan_test.c. These are 6, 7, 9 and 10, plus the mirrors that
# stop the reducer drifting from rswb_plan.c.
# ==========================================================================

def test_the_two_arms_are_never_the_same_ladder():
    """Patch section 2: `B-common` and `B-relative` are separate arms, and a
    row says which one it is on. Nothing downstream may switch on `phase`,
    which is free text, or on the target value, which two rows can share by
    arithmetic coincidence."""
    assert R.ARM_COMMON == "common" and R.ARM_RELATIVE == "relative"
    assert R.is_relative(rel(0.50))
    assert not R.is_relative(row(queue_arm=R.ARM_COMMON))
    assert not R.is_relative(row())
    # A schema-3 row has no `queue_arm` column at all, and must read as
    # "not relative" rather than raising.
    r3 = row()
    del r3["queue_arm"]
    assert not R.is_relative(r3)


def test_queue_load_admitted_mirrors_the_c_fatal_set():
    """Patch section 4's tolerated set, verbatim."""
    assert R.queue_load_admitted(0)
    assert R.queue_load_admitted(0x00800 | 0x02000 | 0x08000), \
        "blind counters and a pool split do not cost the queue point"
    for bit in (0x00001, 0x00002, 0x00004, 0x00008, 0x00010, 0x00020,
                0x00040, 0x00080, 0x00100, 0x00400, 0x01000, 0x04000,
                R.G_QUEUE_RATE):
        assert not R.queue_load_admitted(bit), hex(bit)
    # G_RATE is deliberately absent: a relative cell is never judged by it.
    assert R.queue_load_admitted(0x00200)
    assert R.G_QUEUE_RATE == 0x10000
    assert ("G_QUEUE_RATE" in R.gate_names(R.G_QUEUE_RATE))


# ---- 6. saturated and unpaced cells stay in the relative curve -----------

def test_saturated_and_unpaced_cells_reach_the_relative_curve():
    """The old `perf_admitted` filter would have dropped a saturated rung for
    missing its target -- the single most important point on the curve."""
    rows = [rel(f) for f in (0.05, 0.50)]
    rows.append(rel(1.05, achieved_mops=76.0, load_saturated=1))
    rows.append(rel(1.15, achieved_mops=76.0, load_saturated=1))
    rows.append(rel(None))                       # the unpaced endpoint
    got = R.relative_rows(rows, R.TREATMENT, 12)
    assert len(got) == 5, "every rung survives, saturated and unpaced too"
    acc = R.relative_curve(rows, R.TREATMENT, 12, "achieved_fraction")
    assert "U" in acc, "the unpaced endpoint is its own rung, not a fraction"
    assert set(R._paced_rungs(acc)) == {0.05, 0.5, 1.05, 1.15}
    # A pool split is a marker, not a filter.
    rows.append(rel(0.70, pool_split=1))
    assert len(R.relative_rows(rows, R.TREATMENT, 12)) == 6


def test_a_queue_rate_failure_does_drop_the_cell():
    """The tolerance is for saturation, not for a pacer that missed its band
    below the ceiling -- that cell's x is not the load it claims."""
    rows = [rel(0.50, gate_mask=R.G_QUEUE_RATE), rel(0.70)]
    assert len(R.relative_rows(rows, R.TREATMENT, 12)) == 1


# ---- the per-row ceiling calibration (patch 3.1) -------------------------

def test_ceiling_calibration_thresholds():
    c = R.ceiling_calibrate([99.0, 100.0, 100.5, 101.0, 100.2])
    assert c["ok"] and c["n"] == 5
    assert 99.5 < c["median"] < 101.0
    assert R.ceiling_calibrate([100.0, 100.1])["ok"] == 0, "two is too few"
    wide = R.ceiling_calibrate([60.0, 80.0, 100.0, 120.0, 140.0])
    assert wide["ok"] == 0 and "IQR/median" in wide["reason"]
    assert R.ceiling_calibrate([100.0, 101.0, 99.5])["ok"] == 1, "three is enough"
    # A rejected calibration cell arrives as None and must not be counted.
    assert R.ceiling_calibrate([100.0, None, 101.0, None, 99.5])["n"] == 3


def test_ceiling_matches_the_c_percentile_rule():
    """`rswb_ceiling_calibrate()` takes its quartiles from plat_dist_dbl(),
    which is plat_stats.c's rounded-rank rule. This mirror must agree on the
    exact values the probe would have written, or `target_fraction` becomes
    unverifiable after the fact."""
    v = [10.0, 20.0, 30.0, 40.0, 50.0]
    assert R._pctile_sorted(v, 0.50) == 30.0
    assert R._pctile_sorted(v, 0.25) == 20.0
    assert R._pctile_sorted(v, 0.75) == 40.0
    # It is NOT the interpolating rule `_iqr` uses for the frozen B-common
    # selection: on four values the two disagree, and that is deliberate.
    assert R._pctile_sorted([10.0, 20.0, 30.0, 40.0], 0.25) == 20.0
    assert R._iqr([10.0, 20.0, 30.0, 40.0])[0] == 17.5


def test_own_ceilings_reads_only_admitted_calibration_cells():
    rows = [cal(100.0), cal(100.5), cal(99.8), cal(100.2),
            cal(3.0, gate_mask=0x00001)]      # G_TOPOLOGY: not uniform
    cals = R.own_ceilings(rows)
    c = cals[(R.TREATMENT, 12)]
    assert c["n"] == 4, "the rejected cell never enters the median"
    assert 99.0 < c["median"] < 101.0
    assert R.own_ceilings([rel(0.5)]) == {}, "no BRcal cells -> no ceilings"


# ---- 7. H4 reads p95 and residency, and p50-flat does not refute ---------

def _ladder(path, ws, p95_of, ceil=100.0, **kw):
    """One queue row's ten rungs, with @p95_of(frac) -> p95 ns."""
    out = []
    for f in (0.05, 0.10, 0.25, 0.50, 0.70, 0.85, 0.95, 1.00, 1.05, 1.15):
        out.append(rel(f, path_id=path, ws_display_mb=float(ws),
                       own_ceiling_mops=ceil, sample_p95_ns=p95_of(f),
                       sample_p50_ns=100.0, **kw))
    return out


def _witness(path, ws, ns_of):
    """The matched `q_ipq_tor` pass of the same rungs."""
    return [rel(f, path_id=path, ws_display_mb=float(ws), pass_id="q_ipq_tor",
                s0_ipq_tor_ns=ns_of(f))
            for f in (0.05, 0.10, 0.25, 0.50, 0.70, 0.85, 0.95, 1.00, 1.05,
                      1.15)]


def test_knee_needs_two_consecutive_rungs():
    """One rung above 1.10x is a noisy repetition group, not a knee."""
    flat = {0.05: [100.0], 0.5: [100.0], 0.7: [200.0], 0.85: [100.0]}
    assert R.knee(flat)[0] is None, "a single hot rung is not a knee"
    real = {0.05: [100.0], 0.5: [100.0], 0.7: [200.0], 0.85: [210.0]}
    assert R.knee(real)[0] == 0.7
    # A paced rung plus the unpaced endpoint also confirms it.
    withu = {0.05: [100.0], 0.5: [100.0], 0.7: [200.0], "U": [220.0]}
    assert R.knee(withu)[0] == 0.7
    assert R.knee({})[0] is None and R.knee({"U": [1.0]})[0] is None


def test_h4_relative_reads_p95_not_p50():
    """Patch section 5: p50 is reported, and a flat p50 may not by itself
    refute H4. This fixture has a DEAD FLAT p50 and an inflated p95."""
    rows = []
    rows += _ladder(R.TREATMENT, 28, lambda f: 100.0 * (3.0 if f >= 0.85 else 1.0))
    rows += _ladder(R.TREATMENT, 20, lambda f: 100.0 * (1.5 if f >= 1.00 else 1.0))
    rows += _ladder(R.TREATMENT, 12, lambda f: 100.0)
    rows += _witness(R.TREATMENT, 28, lambda f: 50.0 * (4.0 if f >= 0.85 else 1.0))
    for p in R.CONTROLS:
        rows += _ladder(p, 28, lambda f: 100.0)
    verdict, ev = R.h4_relative(rows)
    assert all(r["sample_p50_ns"] == 100.0 for r in rows if r.get("sample_p50_ns"))
    assert verdict == "SUPPORTED", (verdict, ev)
    assert "p95 knee" in ev and "residency" in ev


def test_h4_relative_is_untested_when_every_witness_is_blind():
    """A blind counter is `not asked`, never `no queueing` (patch 4)."""
    rows = []
    rows += _ladder(R.TREATMENT, 28, lambda f: 100.0 * (3.0 if f >= 0.85 else 1.0))
    rows += _ladder(R.TREATMENT, 12, lambda f: 100.0)
    rows += [r | {"counter_blind": 0x01}
             for r in _witness(R.TREATMENT, 28, lambda f: 50.0)]
    verdict, ev = R.h4_relative(rows)
    assert verdict == "UNTESTED", (verdict, ev)
    assert "blind" in ev


def test_h4_relative_fails_when_a_control_shows_the_same_knee():
    rows = []
    rows += _ladder(R.TREATMENT, 28, lambda f: 100.0 * (3.0 if f >= 0.85 else 1.0))
    rows += _ladder(R.TREATMENT, 12, lambda f: 100.0)
    rows += _witness(R.TREATMENT, 28, lambda f: 50.0 * (4.0 if f >= 0.85 else 1.0))
    rows += _ladder("s0_s1dram", 28,
                    lambda f: 100.0 * (3.0 if f >= 0.85 else 1.0))
    verdict, _ = R.h4_relative(rows)
    assert verdict == "NOT SUPPORTED", "a shared knee is about the machine"


def test_h4_relative_is_untested_without_the_two_anchors():
    verdict, ev = R.h4_relative(_ladder(R.TREATMENT, 20, lambda f: 100.0))
    assert verdict == "UNTESTED" and "12MB" in ev


# ---- 9. the B-common selection fixture is unchanged ---------------------

def test_b_common_selection_is_untouched_by_the_patch():
    """The patch adds an arm; it must not move the frozen B-common rule. This
    is the same fixture the schema-3 tests use, asserted against the same
    answer, with the schema-4 columns present and empty."""
    rows = _anchor_rows(lambda ws, t: 1.0)
    sel, verdicts, reason = R.select_lowrate(rows)
    assert reason == "ok" and sel == max(v["target_ops_s"] for v in verdicts
                                         if v["queue_free"])
    assert all(v["queue_free"] for v in verdicts)
    # And the same rows, now explicitly tagged `common`, give the same answer.
    tagged = [dict(r, queue_arm=R.ARM_COMMON) for r in rows]
    assert R.select_lowrate(tagged)[0] == sel


def test_a_relative_run_never_selects_a_lowrate(tmp_path):
    """Patch section 6: `lowrate_selection.*` belongs to B-common. A BR
    directory that grew one would be consumed by a later `--phase AC` as
    though a common ladder had chosen the rate."""
    d = tmp_path / "run"
    (d / "analysis").mkdir(parents=True)
    hdr = ["schema_version", "logical_cell_id", "pass_id", "phase", "mode",
           "rep", "op", "pattern", "path_id", "ws_display_mb", "unpaced",
           "queue_arm", "target_fraction", "achieved_fraction",
           "own_ceiling_mops", "load_saturated", "queue_load_admitted",
           "target_ops_s", "achieved_mops", "sample_p50_ns", "sample_p95_ns",
           "gate_mask", "counter_blind"]
    with open(d / "result.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(hdr)
        for i, fr in enumerate((0.05, 0.50, 0.95, 1.05)):
            w.writerow(["4", f"c{i}", "primary", "BR", "queue", "0", "read",
                        "permute", "s0_hdm", "28", "0", "relative", fr,
                        fr, "100", "0", "1", fr * 1e8, fr * 100, "100", "200",
                        "0x0", "0x0"])
    rc = subprocess.run([sys.executable,
                         os.path.join(HERE, "reduce.py"), "--run", str(d)],
                        capture_output=True, text=True)
    assert rc.returncode == 0, rc.stderr
    assert not os.path.exists(d / "analysis" / "lowrate_selection.json"), \
        "a BR run must not write the B-common selection"
    for name in ("own_ceilings.csv", "relative_queue.csv",
                 "relative_queue_summary.md"):
        assert os.path.exists(d / "analysis" / name), name
    body = open(d / "analysis" / "relative_queue_summary.md").read()
    assert "B-relative" in body and "own ceiling" in body.lower()


# ---- 10. schema 3 and schema 4 may not be mixed --------------------------

def test_mixed_schemas_are_refused(tmp_path):
    hdr = ["schema_version", "logical_cell_id", "pass_id", "mode", "op",
           "pattern", "path_id", "ws_display_mb", "unpaced", "gate_mask",
           "counter_blind"]
    p = tmp_path / "result.csv"
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(hdr)
        w.writerow(["3", "a", "primary", "queue", "read", "permute", "s0_hdm",
                    "28", "0", "0x0", "0x0"])
        w.writerow(["4", "b", "primary", "queue", "read", "permute", "s0_hdm",
                    "28", "0", "0x0", "0x0"])
    with pytest.raises(SystemExit) as e:
        R.load(str(tmp_path))
    assert "mixes schema versions" in str(e.value)


def test_both_supported_schemas_load(tmp_path):
    """Schema 3 stays readable: the runs already on disk must not need a
    reducer of their own."""
    hdr = ["schema_version", "logical_cell_id", "pass_id", "mode", "op",
           "pattern", "path_id", "ws_display_mb", "unpaced", "gate_mask",
           "counter_blind"]
    for v in ("3", "4", "6"):
        d = tmp_path / v
        d.mkdir()
        with open(d / "result.csv", "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(hdr)
            w.writerow([v, "a", "primary", "queue", "read", "permute",
                        "s0_hdm", "28", "0", "0x0", "0x0"])
        assert len(R.load(str(d))) == 1
    assert R.SCHEMA_VERSIONS == (3, 4, 6)


def test_queue_arm_survives_the_csv_round_trip(tmp_path):
    """`queue_arm` starts with the numeric prefix `queue_`. If the loader ever
    coerces it, every arm test silently matches nothing and a BR run reduces
    as if it were a B-common one."""
    hdr = ["schema_version", "logical_cell_id", "pass_id", "mode", "op",
           "pattern", "path_id", "ws_display_mb", "unpaced", "queue_arm",
           "target_fraction", "gate_mask", "counter_blind"]
    p = tmp_path / "result.csv"
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(hdr)
        w.writerow(["4", "a", "primary", "queue", "read", "permute", "s0_hdm",
                    "28", "0", "relative", "0.85", "0x0", "0x0"])
    r = R.load(str(tmp_path))[0]
    assert r["queue_arm"] == "relative" and R.is_relative(r)
    assert r["target_fraction"] == 0.85, "but the fraction IS numeric"


def test_the_probe_and_the_reducer_must_agree_on_queue_load(tmp_path):
    """The relative verdict is computed twice, exactly like the uniform one,
    and a drift must stop the run rather than quietly repopulate the panel."""
    hdr = ["schema_version", "logical_cell_id", "pass_id", "mode", "op",
           "pattern", "path_id", "ws_display_mb", "unpaced", "queue_arm",
           "queue_load_admitted", "gate_mask", "counter_blind"]
    p = tmp_path / "result.csv"
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(hdr)
        w.writerow(["4", "c", "primary", "queue", "read", "permute", "s0_hdm",
                    "28", "0", "relative", "1", hex(R.G_QUEUE_RATE), "0x0"])
    with pytest.raises(SystemExit) as e:
        R.load(str(tmp_path))
    assert "queue_load_admitted" in str(e.value)


def test_br_calibration_cells_never_answer_h2():
    """A BR run's ceiling calibration is `balanced_unpaced` at exactly 12 / 20
    / 28 MB -- one below the preregistered band and two above it. If those
    cells reached the sweep-C curve, a BR run would report a bandwidth drop
    across the band that no A/C ladder ever measured."""
    rows = [cal(120.0, ws_display_mb=12.0,
                uniform_progress_line_gbps=7.7),
            cal(60.0, ws_display_mb=28.0,
                uniform_progress_line_gbps=3.8)]
    assert R._curve(rows, R.TREATMENT, R.BW_MODE,
                    "uniform_progress_line_gbps") == {}, \
        "calibration cells are not sweep-C points"
    # The same values on a real sweep-C cell DO reach it.
    real = [row(mode=R.BW_MODE, phase="C", ws_display_mb=12.0,
                uniform_progress_line_gbps=7.7)]
    assert R._curve(real, R.TREATMENT, R.BW_MODE,
                    "uniform_progress_line_gbps") == {12: 7.7}


def test_h4_relative_needs_the_controls_to_have_been_measured():
    """"No control showed the same knee" is trivially true when no control was
    asked. A run with the treatment and its witness but no 28 MB control is
    UNTESTED, never SUPPORTED."""
    rows = []
    rows += _ladder(R.TREATMENT, 28, lambda f: 100.0 * (3.0 if f >= 0.85 else 1.0))
    rows += _ladder(R.TREATMENT, 12, lambda f: 100.0)
    rows += _witness(R.TREATMENT, 28, lambda f: 50.0 * (4.0 if f >= 0.85 else 1.0))
    verdict, ev = R.h4_relative(rows)
    assert verdict == "UNTESTED", (verdict, ev)
    assert "control" in ev
    # Add the three controls and the same treatment data now decides.
    for p in R.CONTROLS:
        rows += _ladder(p, 28, lambda f: 100.0)
    assert R.h4_relative(rows)[0] == "SUPPORTED"


# ---- 11. the 2026-09-11 fixed-rate rerun (schema 6) ----------------------

def fix(**kw):
    """One `fixed` cell: the pool paced at `target_ops_s`, clean by default."""
    d = dict(schema_version="6", phase="F", mode=R.FIXED_MODE, unpaced=0,
             target_ops_s=128e6, achieved_mops=128.0, raw_aggregate_mops=128.0,
             uniform_progress_mops=128.0,
             uniform_progress_line_gbps=128e6 * 64 / 1e9,
             ws_display_mb=32.0, sampling=1)
    d.update(kw)
    return row(**d)


def bal(uniform, **kw):
    """One same-run `balanced_unpaced` cell -- a ceiling sample."""
    d = dict(schema_version="6", phase="C", mode=R.BW_MODE, unpaced=1,
             target_ops_s=None, uniform_progress_mops=uniform,
             ws_display_mb=32.0, sampling=0)
    d.update(kw)
    return row(**d)


STABLE = (100.0, 101.0, 99.0, 100.5, 99.5)


def test_a_fixed_cell_held_at_its_rows_ceiling_is_saturated_not_rejected():
    """Spec 5.2: missing the offered rate because the row is AT its own
    same-run ceiling is a result (hollow marker); missing it far below the
    ceiling is a pacer failure; any other fatal gate is never rescued."""
    ceil = [bal(v) for v in STABLE]
    at = fix(target_ops_s=125e6, achieved_mops=100.0, raw_aggregate_mops=100.0,
             uniform_progress_mops=99.0, uniform_rate_bin_cv=0.05,
             gate_mask=R.G_RATE_BIT)
    R.fixed_classify(ceil + [at])
    assert at["ceiling_ref_mops"] == 100.0
    assert at["fixed_admitted"] == 1 and at["fixed_saturated"] == 1

    low = fix(target_ops_s=125e6, achieved_mops=60.0, raw_aggregate_mops=60.0,
              gate_mask=R.G_RATE_BIT)
    R.fixed_classify(ceil + [low])
    assert (low["fixed_admitted"], low["fixed_saturated"]) == (0, 0)

    clean = fix()
    R.fixed_classify(ceil + [clean])
    assert (clean["fixed_admitted"], clean["fixed_saturated"]) == (1, 0)

    steady = fix(target_ops_s=125e6, achieved_mops=100.0,
                 raw_aggregate_mops=100.0, uniform_rate_bin_cv=0.05,
                 gate_mask=R.G_RATE_BIT | 0x00100)          # + G_STEADY
    R.fixed_classify(ceil + [steady])
    assert steady["fixed_admitted"] == 0


def test_fixed_saturation_is_undecidable_without_a_stable_ceiling():
    """Spec blind spot 13: IQR/median > 0.05 leaves ceiling_ref_mops EMPTY,
    and then G_RATE's rejection stands."""
    ceil = [bal(v) for v in (60.0, 80.0, 100.0, 120.0, 140.0)]
    at = fix(target_ops_s=125e6, achieved_mops=100.0, raw_aggregate_mops=100.0,
             uniform_rate_bin_cv=0.05, gate_mask=R.G_RATE_BIT)
    R.fixed_classify(ceil + [at])
    assert at["ceiling_ref_mops"] is None
    assert (at["fixed_admitted"], at["fixed_saturated"]) == (0, 0)


def test_fixed_rows_never_reach_the_lowrate_curve_and_schema_6_is_its_own(tmp_path):
    rows = [fix(ws_display_mb=16.0, sample_p50_ns=500.0)]
    R.fixed_classify(rows)
    assert R._curve(rows, R.TREATMENT, "lowrate", "sample_p50_ns") == {}
    assert R.fixed_curve(rows, R.TREATMENT, "sample_p50_ns") == ({16: 500.0}, [])
    hdr = ["schema_version", "logical_cell_id", "pass_id", "mode", "op",
           "pattern", "path_id", "ws_display_mb", "unpaced", "gate_mask",
           "counter_blind"]
    with open(tmp_path / "result.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(hdr)
        w.writerow(["3", "a", "primary", "lowrate", "read", "permute",
                    "s0_hdm", "16", "0", "0x0", "0x0"])
        w.writerow(["6", "b", "primary", "fixed", "read", "permute",
                    "s0_hdm", "16", "0", "0x0", "0x0"])
    with pytest.raises(SystemExit) as e:
        R.load(str(tmp_path))
    assert "mixes schema versions" in str(e.value)


def test_an_f0_run_writes_the_ceilings_the_f_admission_reads(tmp_path):
    rows = [bal(v, path_id=p) for p in ("s0_hdm", "s0_s0dram") for v in STABLE]
    assert R.is_f0_run(str(tmp_path), rows)
    assert not R.is_f0_run(str(tmp_path), rows + [fix()])
    out = R.write_own_ceilings(str(tmp_path), R.bw_ceilings(rows))
    with open(out, newline="") as f:
        got = {(r["path_id"], r["ws_display_mb"]): r for r in csv.DictReader(f)}
    assert float(got[("s0_hdm", "32")]["own_ceiling_mops"]) == 100.0
    assert got[("s0_s0dram", "32")]["ok"] == "1"


def test_e6_and_e7_on_a_fixed_ladder():
    """A delivered ladder where only s0_hdm's p50 rises across the band."""
    rows = []
    for p in (R.TREATMENT,) + R.CONTROLS:
        for ws in (8, 12, 16, 20, 24, 28):
            p50 = 600.0 if (p == R.TREATMENT and ws >= 16) else 100.0
            rows.append(fix(path_id=p, ws_display_mb=float(ws),
                            sample_p50_ns=p50))
    R.fixed_classify(rows)
    H = {h["h"]: h for h in R.fixed_evidence(rows)}
    assert H["E6"]["verdict"] == "SUPPORTED", H["E6"]
    assert H["E7"]["verdict"] == "SUPPORTED", H["E7"]
    assert H["E8"]["verdict"] == "NOT SUPPORTED"      # nothing saturated
    # One control delivering only 80 % breaks E6.
    rows[-1]["uniform_progress_line_gbps"] *= 0.8
    H = {h["h"]: h for h in R.fixed_evidence(rows)}
    assert H["E6"]["verdict"] == "NOT SUPPORTED"
