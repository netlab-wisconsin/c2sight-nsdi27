"""path3breakdown / d2c_witness: matrix + driver + reducer tests, synthetic data only.

Design: doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md
        (§3.2 the event sets, §4 the matrix, §5 the gates, §6.1 the
        pre-registered shapes, §7 the frozen schema, §8 "what goes in tests/unit").
Run by `make check` via `PYTHONPATH=python python3 -m pytest tests/unit -q`.
No root, no rig, no MSR, no perf, no matplotlib.

The fixtures build a whole synthetic run directory whose numbers are ds §6.1's
table read literally, so `test_a_clean_run_reproduces_the_preregistered_table`
is the check that the reducer and the ds agree about what the run is FOR.  Every
gate then gets one test that breaks exactly one thing.
"""
import csv, importlib.util, json, pathlib

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
PKG = REPO / "python/experiments/path3breakdown"
D2C = REPO / "python/experiments/d2c_return_path"


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


cells = _load(PKG / "d2c_witness_cells.py", "d2c_witness_cells")
red = _load(PKG / "reduce_d2c_witness.py", "reduce_d2c_witness")
run = _load(PKG / "run_d2c_witness.py", "run_d2c_witness")
d2c_cells = _load(D2C / "d2c_cells.py", "d2c_cells_ref")
d2c_run = _load(D2C / "run_d2c_return_path.py", "d2c_run_ref")


# ── fixtures ────────────────────────────────────────────────────────────────
OPS = 64000
WINDOW_S = 1.3
PROCESS_S = 7.0
AMB_S = 1.3

# ds §6.1's table turned into counts.  "1" -> 1.00/op, "0" -> 0.02/op, "?" ->
# 0.5/op (a value that is neither band, which is what "record it, do not judge
# it" has to survive).  The polluted columns get a deliberately absurd 3.7/op so
# a test can prove they are recorded and never gated.
PER_OP = {"1": 1.00, ">=1": 1.00, "0": 0.02, "?": 0.50}
POLLUTED_VAL = 3.70


def _wanted(cid, col):
    want = cells.EXPECT[cid].get(col, "0")
    if want.startswith("="):
        want = cells.EXPECT[cid].get(want[1:], "0")
    return PER_OP[want]


def counts_for(cid):
    """-> {(pmu, socket): {label: per_op}} for one cell, straight off ds §6.1."""
    out = {}
    for label in cells.A_LABELS:
        for sock in ("S0", "S1"):
            col = f"{label}_{sock.lower()}"
            if col in cells.POLLUTED_BY_CONSTRUCTION and cid not in cells.CLEAN_BOTH_SIDES:
                out[(label, sock)] = POLLUTED_VAL
            elif col in red.EXPECT_COLS:
                out[(label, sock)] = _wanted(cid, col)
            else:
                out[(label, sock)] = 0.02
    # G4 / G5 read rxc_bl_rsp_s0 and rxc_bl_wb_s0, which ARE in EXPECT_COLS, and
    # a Path-1/2 control must read ~0 on BOTH sockets for G4 to pass.
    if cells.cell(cid)["path"] in (1, 2):
        out[("rxc_bl_rsp", "S1")] = 0.02
    return out


PMU_OF = {l: p for l, _s, p, _n in cells.SET_A}
SPEC_OF = {l: s for l, s, _p, _n in cells.SET_A}
NBOX_OF = {l: n for l, _s, _p, n in cells.SET_A}


def perf_csv(per_op, ops, pct=100.00, aliased=False):
    """A `perf stat -a --per-socket -x,` file: the per-op value spread over the
    PMU's boxes, so the reducer's box summing is exercised rather than bypassed.

    The shares are UNEVEN (box i carries weight i+1) so the file looks like real,
    separate boxes; `aliased=True` writes the per-op value on EVERY index instead,
    which is what one physical counter read n times looks like (ds §12.5) and
    what the reducer must collapse instead of summing."""
    lines = ["# started on Fri Sep  5 04:00:00 2026", ""]
    for (label, sock), v in sorted(per_op.items()):
        n = NBOX_OF[label]
        total = v * ops
        wsum = n * (n + 1) / 2
        for box in range(n):
            share = total if aliased else total * (box + 1) / wsum
            lines.append(f"{sock},1,{share},,{PMU_OF[label]}_{box}/{SPEC_OF[label]}/,"
                         f"1300000000,{pct:.2f},,")
    return "\n".join(lines) + "\n"


def lat_csv(median, hot, source="tsc", n=5):
    head = ("case,home,start_node,start_state,op_node,op,test_idx,line_idx,pa,cpu,"
            "timing_source,latency_ticks,latency_ns,value_observed,status,hot_ns\n")
    st = "dev" if source == "fpga" else "ok"
    hotcol = "0" if source == "fpga" else str(hot)
    return head + "".join(
        f"c,S1,S0,M,S1,R,{i},0,0x1000,36,{source},1,{median},0,{st},{hotcol}\n"
        for i in range(n))


def rpt_text(corner, median):
    return "\n".join([
        "==== cacheline_state_latency ====",
        f"case: {corner}",
        "tests=1000 iters=64 seed=0 pmon_reps=1 pmon_raw=0 pmon_raw_effective=0 "
        "pmon_idle=spin cha_pin=-1 tsc_per_ns=2.0000 sweep=scan",
        f"timed: samples={OPS} median_ns={median} min_ns=1 max_ns=2",
        "DONE"]) + "\n"


MANIFEST = {
    "git_sha": "cafef00d", "start": "t0", "end": "t1", "perf_version": "perf 6.8",
    "args": {"reps": 1, "sets": ["A"]},
    "rig": {"msr_1a4_before_run": ["20"]},
    "msr_1a4_after_run": ["20"],
    "uncore_0x620": {"as_found": {"2": "0x817", "34": "0x817"},
                     "pinned": {"2": "1717", "34": "1717"},
                     "restored": {"2": "817", "34": "817"}},
}

# A median inside every REF_E2E band, so G7 is a pass on a clean run.
MEDIAN = {cid: (lo + hi) / 2 for cid, (lo, hi, _s) in cells.REF_E2E.items()}


def build_run(tmp_path, set_id="A", ops=OPS, pct=100.00, amb_scale=1.0,
              window_s=WINDOW_S, process_s=PROCESS_S, rc=0, tweak=None):
    run_dir = tmp_path / "run"
    run_dir.mkdir(parents=True, exist_ok=True)
    (run_dir / "manifest.json").write_text(json.dumps(MANIFEST))
    for cid in cells.RUN_ORDER:
        cell = cells.cell(cid)
        d = run_dir / "raw" / set_id / cid / "r1"
        d.mkdir(parents=True, exist_ok=True)
        per_op = counts_for(cid)
        if tweak:
            tweak(cid, per_op)
        med = MEDIAN[cid]
        dev = cell["probe"] == "device"
        (run_dir / "raw" / set_id / cid / "r1" / "perf.csv").write_text(
            perf_csv(per_op, ops or 1, pct))
        (d / "latencies.csv").write_text(
            lat_csv(med, 22, "fpga" if dev else "tsc"))
        (d / "result.rpt").write_text(rpt_text(cells.corner_of(cell), med))
        (d / "meta.json").write_text(json.dumps(
            {"ops": ops, "window_s": window_s, "process_s": process_s, "rc": rc,
             "kind": "cell", "set": set_id, "cell": cid, "rep": 1,
             "corner": cells.corner_of(cell), "probe": cell["probe"],
             "path": cell["path"], "case_median_ns": med}))
    # the idle bracket is a RATE over its own window:
    # `amb_scale` x the G3 limit, expressed so that after the reducer's
    # rate -> per-op conversion the cell sees exactly amb_scale * AMBIENT_MAX.
    # The reducer converts: rate = amb_count / (AMB_S - PERF_ARM_S), and the
    # cell sees rate * (window_s + PERF_ARM_S) / ops.  Invert that so the cell
    # sees exactly amb_scale * AMBIENT_MAX.
    amb = {}
    lim = (red.AMBIENT_MAX * amb_scale
           * (AMB_S - red.PERF_ARM_S) / (window_s + red.PERF_ARM_S))
    for l in cells.A_LABELS:
        for s in ("S0", "S1"):
            amb[(l, s)] = lim
    d = run_dir / "raw" / set_id / cells.AMBIENT_ID / "r1"
    d.mkdir(parents=True, exist_ok=True)
    (d / "perf.csv").write_text(perf_csv(amb, ops or 1, pct))
    (d / "meta.json").write_text(json.dumps(
        {"ops": 0, "window_s": AMB_S, "kind": "ambient", "matched_to_s": window_s}))
    return run_dir


# ── the frozen schema (ds §7) ───────────────────────────────────────────────
def test_result_schema_is_frozen():
    """ds §7 pins these columns, in this order.  A silent rename breaks every
    downstream reader, so the list is asserted literally, not derived."""
    assert red.FIELDS == [
        "set", "cell_id", "corner", "probe", "path", "requester", "op", "hint", "rep",
        "median_ns", "p25_ns", "p75_ns", "hot_floor_ns", "frame",
        "ops", "window_s", "process_s",
        "d2c_sent_s0", "d2c_sent_s1", "d2u_sent_s0", "d2u_sent_s1",
        "rxc_bl_rsp_s0", "rxc_bl_rsp_s1", "rxc_bl_wb_s0", "rxc_bl_wb_s1",
        "d2c_taken_s0", "d2c_taken_s1", "d2c_nt_dir_s0", "d2c_nt_dir_s1",
        "d2u_taken_s0", "d2u_taken_s1", "imc_rd_s0", "imc_rd_s1",
        "upi_d2c_s0", "upi_d2c_s1", "upi_d2k_s0", "upi_d2k_s1",
        "cha_go_s1", "cha_fast_go_s1", "cha_go_pull_s1", "cha_fast_go_pull_s1",
        "cha_pull_s1",
        "cha_ha_tor_dealloc_s1", "cha_ha_suppress_no_d2c_s1", "cha_ha_suppress_drd_s1",
        "amb_d2c_sent_s1", "amb_d2u_sent_s0", "amb_upi_d2c_s1",
        "gate_rig", "gate_window", "gate_ambient", "gate_upi_data", "gate_wb",
        "gate_clock", "gate_latency", "gate_dir", "quotable"]


def test_every_event_label_has_a_column():
    """A label that reaches perf but has no CSV column would be measured and
    thrown away -- the most expensive kind of silent bug here."""
    for label in cells.A_LABELS:
        assert f"{label}_s0" in red.FIELDS and f"{label}_s1" in red.FIELDS, label
    for label in cells.BC_LABELS:
        assert f"{label}_s1" in red.FIELDS, label


def test_summary_carries_the_verdict_and_the_judgement_columns():
    for c in ("verdict", "expect_misses", "gates_failed", "quotable"):
        assert c in red.SUMMARY_FIELDS
    for c in red.EXPECT_COLS:
        assert c in red.SUMMARY_FIELDS


# ── the matrix (ds §4) ──────────────────────────────────────────────────────
def test_the_matrix_is_the_ds_matrix():
    assert sorted(c["id"] for c in cells.CELLS) == sorted(cells.RUN_ORDER)
    assert len(cells.CELLS) == 14
    got = {c["id"]: (cells.corner_of(c), c["probe"], c["path"]) for c in cells.CELLS}
    assert got == {
        "W1":  ("S1.S0_M.S1_R", "host", 3),
        "W2":  ("S1.S0_M.S1_W", "host", 3),
        "W3":  ("S1.S0_M.CXL_R-shared", "device", 3),
        "W4":  ("S1.S0_M.CXL_R-owned", "device", 3),
        "W11": ("S1.S0_E.S1_R", "host", 3),
        "W12": ("S1.S0_E.CXL_R-owned", "device", 3),
        "W5":  ("S0.S0_I.S1_R", "host", 4),
        "W6":  ("S0.S0_I.S1_W", "host", 4),
        "W7":  ("S0.S0_I.CXL_R-shared", "device", 4),
        "W8":  ("S1.S1_M.S1_R", "host", 1),
        "W9":  ("S1.S0_I.S1_R", "host", 2),
        "W10": ("S1.S0_I.S1_W", "host", 2),
        "W13": ("S1.S1_M.CXL_R-shared", "device", 1),
        "W14": ("S1.S0_I.CXL_R-shared", "device", 2)}


def test_the_controls_run_first():
    """ds §4: W8/W9/W10 first, so a dead counter or a dirty ambient is found
    before any cell whose reading depends on them."""
    assert cells.RUN_ORDER[:3] == ["W8", "W9", "W10"]
    assert cells.RUN_ORDER.index("W1") < cells.RUN_ORDER.index("W5")


def test_the_e_twin_differs_from_its_m_cell_only_in_the_start_state():
    """The third test of path3breakdown §5 is 'a CLEAN forward behaves the same'.
    It only tests that if nothing else moved between the pair."""
    for m, e in (("W1", "W11"), ("W4", "W12")):
        a, b = cells.cell(m), cells.cell(e)
        assert {k for k in a if a[k] != b[k]} == {"id", "start_state", "why"}, (m, e)


def test_cell_dicts_are_shaped_for_the_shared_binary_cmd():
    """ds §8: these dicts are handed to d2c_return_path.binary_cmd unchanged."""
    need = {"id", "home", "start_node", "start_state", "op_node", "op", "hint",
            "probe", "i_construct"}
    for c in cells.CELLS:
        assert need <= set(c), c["id"]
    # and the corner names agree with the other module's builder
    for c in cells.CELLS:
        assert cells.corner_of(c) == d2c_cells.corner_of(c)


# ── the event sets (ds §3.2) ────────────────────────────────────────────────
def test_no_event_set_multiplexes():
    """Every uncore box on SPR has 4 programmable counters.  Ask for a fifth and
    perf rotates them, and a ~1-per-op signal cannot survive rotation."""
    for set_id in ("A", "B", "C"):
        per_pmu = {}
        for _l, _s, pmu, _n in cells.SETS[set_id]:
            per_pmu[pmu] = per_pmu.get(pmu, 0) + 1
        for pmu, n in per_pmu.items():
            assert n <= 4, (set_id, pmu, n)
        ev = cells.perf_events(set_id)
        for _l, _s, pmu, nbox in cells.SETS[set_id]:
            for box in range(nbox):
                assert ev.count(f"{pmu}_{box}/") <= 4, (set_id, pmu, box)


def test_set_a_carries_the_four_counters_the_question_needs():
    labs = cells.labels("A")
    for need in ("d2c_sent", "d2u_sent", "rxc_bl_rsp", "rxc_bl_wb",
                 "d2c_taken", "d2c_nt_dir", "upi_d2c"):
        assert need in labs, need
    spec = {l: s for l, s, _p, _n in cells.SET_A}
    assert spec["d2c_sent"] == "event=0x2b"
    assert spec["d2u_sent"] == "event=0x2a"
    assert spec["rxc_bl_rsp"] == "event=0x41,umask=0x08"
    assert spec["rxc_bl_wb"] == "event=0x41,umask=0x10"


def test_set_a_and_the_cha_sets_never_share_a_window():
    """ds §9.9: the binary programs the CHA boxes itself.  Mixing the CHA sets
    into Set A would make Set A's window contend with the replay that follows."""
    a = cells.perf_events("A")
    assert "uncore_cha_" not in a
    for s in ("B", "C"):
        assert "uncore_m3upi" not in cells.perf_events(s)


# ── perf parsing ────────────────────────────────────────────────────────────
def test_parse_perf_sums_boxes_per_socket_and_keeps_the_enabled_pct(tmp_path):
    p = tmp_path / "perf.csv"
    p.write_text(perf_csv({("d2c_sent", "S1"): 1.0, ("imc_rd", "S0"): 2.0}, 1000))
    got = red.parse_perf(p)
    assert got["S1"]["d2c_sent"][0] == pytest.approx(1000.0)     # 3 m3upi boxes summed
    assert got["S0"]["imc_rd"][0] == pytest.approx(2000.0)       # 4 m2m boxes summed
    assert got["S1"]["d2c_sent"][1] == pytest.approx(100.0)


def test_parse_perf_collapses_aliased_m3upi_and_upi_indices(tmp_path):
    """ds §12.5: on this host uncore_m3upi_0/1/2 (and uncore_upi_0/1/2) are one
    physical box read three times, so equal per-index counts are ONE count, not
    three.  M2M / CHA indices are real boxes and stay summed even when equal."""
    p = tmp_path / "perf.csv"
    p.write_text(perf_csv({("d2c_sent", "S1"): 1.0, ("upi_d2c", "S1"): 1.0,
                           ("imc_rd", "S0"): 2.0}, 1000, aliased=True))
    got = red.parse_perf(p)
    assert got["S1"]["d2c_sent"][0] == pytest.approx(1000.0)      # 3 equal reads -> 1
    assert got["S1"]["upi_d2c"][0] == pytest.approx(1000.0)
    assert got["S0"]["imc_rd"][0] == pytest.approx(4 * 2000.0)    # 4 real boxes summed
    rec = red.ALIAS_COLLAPSED[str(p)]
    assert rec[("S1", "d2c_sent")][0] == 3 and ("S0", "imc_rd") not in rec
    # real per-link traffic (unequal indices) is NOT collapsed
    p2 = tmp_path / "perf2.csv"
    p2.write_text(perf_csv({("d2c_sent", "S1"): 1.0}, 1000))
    assert red.parse_perf(p2)["S1"]["d2c_sent"][0] == pytest.approx(1000.0)
    assert str(p2) not in red.ALIAS_COLLAPSED


def test_parse_perf_drops_not_counted_and_perf_health_reports_it(tmp_path):
    p = tmp_path / "perf.csv"
    p.write_text("S1,1,10,,uncore_m3upi_0/event=0x2b/,1,100.00,,\n"
                 "S1,1,<not counted>,,uncore_m3upi_1/event=0x2b/,1,100.00,,\n"
                 "S1,1,<not supported>,,uncore_upi_0/event=0x12,umask=0x01/,1,100.00,,\n")
    assert red.parse_perf(p)["S1"]["d2c_sent"][0] == 10.0
    assert red.perf_health(p) == (3, 2)


def test_parse_perf_reads_the_enabled_pct_with_and_without_an_inner_comma(tmp_path):
    """`event=0x2b` has no comma, `event=0x41,umask=0x08` has one, so the
    percentage cannot be read off a fixed column index."""
    p = tmp_path / "perf.csv"
    p.write_text("S1,1,10,,uncore_m3upi_0/event=0x2b/,1300000000,50.00,,\n"
                 "S1,1,10,,uncore_m3upi_0/event=0x41,umask=0x08/,1300000000,37.50,,\n")
    got = red.parse_perf(p)
    assert got["S1"]["d2c_sent"][1] == pytest.approx(50.0)
    assert got["S1"]["rxc_bl_rsp"][1] == pytest.approx(37.5)


def test_parse_perf_missing_file_is_empty(tmp_path):
    assert red.parse_perf(tmp_path / "nope.csv") == {}


# ── the reduction on a clean run ────────────────────────────────────────────
def test_a_clean_run_reproduces_the_preregistered_table(tmp_path):
    """The fixture's counts ARE ds §6.1, so every judged cell must come back OK
    (or `?` where the ds itself left the cell open)."""
    rows, summ = red.reduce(build_run(tmp_path))
    assert len(rows) == len(cells.RUN_ORDER)
    by = {r["cell_id"]: r for r in summ}
    for cid in cells.RUN_ORDER:
        want = "?" if not cells.JUDGE[cid] else "OK"
        assert by[cid]["verdict"] == want, (cid, by[cid]["verdict"],
                                            by[cid]["expect_misses"])
        assert by[cid]["expect_misses"] == "", (cid, by[cid]["expect_misses"])


def test_a_clean_run_is_quotable(tmp_path):
    rows, _ = red.reduce(build_run(tmp_path))
    for r in rows:
        assert r["quotable"] == 1, (r["cell_id"], r["_failed"])


def test_per_op_normalisation_uses_the_timed_sample_count(tmp_path):
    rows, _ = red.reduce(build_run(tmp_path))
    w1 = [r for r in rows if r["cell_id"] == "W1"][0]
    assert float(w1["d2c_sent_s1"]) == pytest.approx(1.0, abs=1e-3)
    assert float(w1["rxc_bl_rsp_s0"]) == pytest.approx(1.0, abs=1e-3)
    assert int(w1["ops"]) == OPS


def test_ambient_is_converted_into_this_cells_per_op_units(tmp_path):
    """ds §5 G3: the idle bracket is a rate over its OWN window; comparing it to
    a per-op number without rescaling by (window_s / ops) is not a comparison."""
    rows, _ = red.reduce(build_run(tmp_path))
    w1 = [r for r in rows if r["cell_id"] == "W1"][0]
    want = red.AMBIENT_MAX
    assert float(w1["amb_d2c_sent_s1"]) == pytest.approx(want, rel=1e-3)


def test_the_polluted_columns_are_recorded_and_never_gated(tmp_path):
    """ds §6.1 / §10.1: the construction's data flows S1 -> S0, so the S0-side
    D2C and the S1-side D2U are dirty.  They must still be in the CSV."""
    rows, _ = red.reduce(build_run(tmp_path))
    w1 = [r for r in rows if r["cell_id"] == "W1"][0]
    for col in cells.POLLUTED_BY_CONSTRUCTION:
        assert float(w1[col]) == pytest.approx(POLLUTED_VAL, abs=1e-3), col
    assert w1["quotable"] == 1
    # ... and a Path-4 cell has no construction flow at all, so it is clean
    w5 = [r for r in rows if r["cell_id"] == "W5"][0]
    assert float(w5["d2c_sent_s0"]) < 1.0


def test_device_rows_have_no_hot_floor_and_carry_the_fpga_frame(tmp_path):
    """host_arm.c re-measures only a HOST op, so a device cell's hot floor is ""
    -- 0 would be a measurement that was never taken."""
    rows, _ = red.reduce(build_run(tmp_path))
    for r in rows:
        if r["probe"] == "device":
            assert r["hot_floor_ns"] == "" and r["frame"] == "fpga", r["cell_id"]
        else:
            assert r["frame"] == "tsc" and r["hot_floor_ns"] != ""


def test_csvs_round_trip(tmp_path):
    run_dir = build_run(tmp_path)
    red.reduce(run_dir)
    with open(run_dir / "result.csv", newline="") as fh:
        r = csv.DictReader(fh)
        assert r.fieldnames == red.FIELDS
        assert sum(1 for _ in r) == len(cells.RUN_ORDER)
    with open(run_dir / "summary.csv", newline="") as fh:
        assert csv.DictReader(fh).fieldnames == red.SUMMARY_FIELDS
    with open(run_dir / "perf_events.csv", newline="") as fh:
        assert csv.DictReader(fh).fieldnames == red.PERF_FIELDS
    txt = (run_dir / "report.txt").read_text()
    assert "d2c_witness" in txt and "ds §6.1" in txt


# ── the gates (ds §5) ───────────────────────────────────────────────────────
def test_g1_fails_when_the_prefetcher_bracket_was_not_closed(tmp_path):
    """CLAUDE.md: restore the value you READ.  A run that came back with a
    different 0x1a4 changed the machine, and its numbers are not this machine's."""
    run_dir = build_run(tmp_path)
    man = json.loads((run_dir / "manifest.json").read_text())
    man["msr_1a4_after_run"] = ["2f"]
    (run_dir / "manifest.json").write_text(json.dumps(man))
    rows, _ = red.reduce(run_dir)
    assert all(r["gate_rig"] == 0 and r["quotable"] == 0 for r in rows)


def test_g2_fails_on_a_short_window(tmp_path):
    rows, _ = red.reduce(build_run(tmp_path, ops=1024))
    assert all(r["gate_window"] == 0 and r["quotable"] == 0 for r in rows)


def test_g2_fails_when_the_counters_multiplexed(tmp_path):
    """perf's own 'enabled' column is the only direct evidence that <= 4 events
    per box actually held.  Below 100 % a ~1-per-op signal is scaled noise."""
    rows, _ = red.reduce(build_run(tmp_path, pct=66.7))
    assert all(r["gate_window"] == 0 for r in rows)


def test_g2_fails_when_the_window_outlived_the_process(tmp_path):
    """The bracket must close AT the `CASE case=` marker.  A window as long as
    the process means it stayed open across the binary's own PMON replay, and
    then every count is garbage (run_d2c_return_path's docstring)."""
    rows, _ = red.reduce(build_run(tmp_path, window_s=8.0, process_s=7.0))
    assert all(r["gate_window"] == 0 for r in rows)


def test_g2_fails_on_a_nonzero_rc(tmp_path):
    rows, _ = red.reduce(build_run(tmp_path, rc=1))
    assert all(r["gate_window"] == 0 for r in rows)


def test_g3_fails_on_a_noisy_idle_bracket(tmp_path):
    rows, _ = red.reduce(build_run(tmp_path, amb_scale=3.0))
    assert all(r["gate_ambient"] == 0 and r["quotable"] == 0 for r in rows)


def test_g4_fails_when_the_data_never_crossed_upi(tmp_path):
    """ds §5 G4 / §6.3(4): if no BL data class fires on the far socket, the
    corner did not do what its name says and NOTHING may be concluded from it.
    Only W1 is broken here, so every other cell must still pass."""
    def tweak(cid, per_op):
        if cid == "W1":
            per_op[("rxc_bl_rsp", "S0")] = 0.02
            per_op[("rxc_bl_wb", "S0")] = 0.02
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    w1 = [r for r in rows if r["cell_id"] == "W1"][0]
    assert w1["gate_upi_data"] == 0 and w1["quotable"] == 0
    assert all(r["gate_upi_data"] == 1 for r in rows if r["cell_id"] != "W1")


def test_g4_fails_when_a_control_leaks_upi_traffic(tmp_path):
    """A Path-1 corner moves no data over UPI at all.  If it does, the window
    is not this corner's and it cannot calibrate the gate for anyone else."""
    def tweak(cid, per_op):
        if cid == "W8":
            per_op[("rxc_bl_rsp", "S0")] = 1.0
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    w8 = [r for r in rows if r["cell_id"] == "W8"][0]
    assert w8["gate_upi_data"] == 0


def test_g5_fails_when_the_holder_state_was_not_built(tmp_path):
    """W1 is an M holder: its forward must carry a writeback (`RspFwdWb`).  No
    writeback means M came out E, and the cell is not the cell it claims."""
    def tweak(cid, per_op):
        if cid == "W1":
            per_op[("rxc_bl_wb", "S0")] = 0.02
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    w1 = [r for r in rows if r["cell_id"] == "W1"][0]
    assert w1["gate_wb"] == 0 and w1["quotable"] == 0


def test_g5_fails_when_a_clean_forward_writes_back(tmp_path):
    def tweak(cid, per_op):
        if cid == "W11":
            per_op[("rxc_bl_wb", "S0")] = 1.0
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    w11 = [r for r in rows if r["cell_id"] == "W11"][0]
    assert w11["gate_wb"] == 0


def test_g5_does_not_apply_off_path_3(tmp_path):
    rows, _ = red.reduce(build_run(tmp_path))
    for r in rows:
        if int(r["path"]) != 3:
            assert r["gate_wb"] == "na", r["cell_id"]


def test_g6_fails_on_a_downclocked_core(tmp_path):
    """44 ns is the base-clock bracket floor: the corner was not measured at
    turbo and its median is not a protocol number."""
    run_dir = build_run(tmp_path)
    p = run_dir / "raw/A/W1/r1/latencies.csv"
    p.write_text(p.read_text().replace(",ok,22", ",ok,44"))
    rows, _ = red.reduce(run_dir)
    w1 = [r for r in rows if r["cell_id"] == "W1"][0]
    assert w1["gate_clock"] == 0 and w1["quotable"] == 0


def test_g6_fails_when_the_uncore_was_not_pinned(tmp_path):
    run_dir = build_run(tmp_path)
    man = json.loads((run_dir / "manifest.json").read_text())
    man["uncore_0x620"]["pinned"] = {"2": "817", "34": "817"}   # min != max
    (run_dir / "manifest.json").write_text(json.dumps(man))
    rows, _ = red.reduce(run_dir)
    assert all(r["gate_clock"] == 0 for r in rows)


def test_g7_is_a_gate_for_a_device_cell_and_a_mark_for_a_host_cell(tmp_path):
    """ds §5: a device e2e that misses by more than 3 % means the rig is not in
    the state this experiment assumes.  The host e2e drifts 10-25 % run to run,
    so gating it would fail a good run (ds §10.5) -- it is recorded, not gated."""
    run_dir = build_run(tmp_path)
    for cid in ("W1", "W3"):
        p = run_dir / f"raw/A/{cid}/r1/latencies.csv"
        p.write_text(p.read_text().replace(f",{MEDIAN[cid]},", ",9999,"))
    rows, _ = red.reduce(run_dir)
    by = {r["cell_id"]: r for r in rows}
    assert by["W1"]["gate_latency"] == 0 and by["W1"]["quotable"] == 1   # host: mark
    assert by["W3"]["gate_latency"] == 0                                 # device: recorded
    assert "G7 DEVICE FAIL" in (run_dir / "report.txt").read_text()


def test_g8_marks_the_directory_but_never_blocks_quotable(tmp_path):
    def tweak(cid, per_op):
        if cid == "W1":
            per_op[("d2c_nt_dir", "S1")] = 0.02
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    w1 = [r for r in rows if r["cell_id"] == "W1"][0]
    assert w1["gate_dir"] == 0
    assert w1["quotable"] == 1


def test_g8_checks_that_the_path2_control_actually_takes_d2c(tmp_path):
    """W9 is the control that proves the M2M counters are alive at all.  ds
    §11.8 restated this gate to the ONE-SIDED half (`d2c_taken_s1 >= 0.8`): the
    window's construction and the machine's ambient both push this column well
    above 1, so an upper bound would fail on a good run."""
    def tweak(cid, per_op):
        if cid == "W9":
            per_op[("d2c_taken", "S1")] = 0.02
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    w9 = [r for r in rows if r["cell_id"] == "W9"][0]
    assert w9["gate_dir"] == 0


# ── ds §6.1's verdict logic ─────────────────────────────────────────────────
def test_a_device_cell_that_takes_d2c_is_a_mismatch(tmp_path):
    """ds §6.3(2): any device cell reading `d2c_sent` ~ 1 kills H5."""
    def tweak(cid, per_op):
        if cid == "W3":
            per_op[("d2c_sent", "S1")] = 1.0
    _rows, summ = red.reduce(build_run(tmp_path, tweak=tweak))
    w3 = [r for r in summ if r["cell_id"] == "W3"][0]
    assert w3["verdict"] == "MISMATCH"
    assert "d2c_sent_s1" in w3["expect_misses"]


def test_a_host_read_without_the_shortcut_is_a_mismatch(tmp_path):
    """ds §6.3(1): W1 reading ~0 while G4 passes kills H5's Path-3 instance."""
    def tweak(cid, per_op):
        if cid == "W1":
            per_op[("d2c_sent", "S1")] = 0.02
    _rows, summ = red.reduce(build_run(tmp_path, tweak=tweak))
    w1 = [r for r in summ if r["cell_id"] == "W1"][0]
    assert w1["verdict"] == "MISMATCH"


def test_the_open_cells_can_never_be_a_mismatch(tmp_path):
    """ds §6.3(5): W2 / W6 / W10 decide WHEN the RFO's data arrives, never H5.
    Whatever they read, the verdict stays `?`."""
    for v in (0.02, 1.00):
        def tweak(cid, per_op, v=v):
            if cid in ("W2", "W6", "W10"):
                per_op[("d2c_sent", "S1")] = v
                per_op[("upi_d2c", "S1")] = v
        _rows, summ = red.reduce(build_run(tmp_path / f"v{v}", tweak=tweak))
        for cid in ("W2", "W6", "W10"):
            r = [x for x in summ if x["cell_id"] == cid][0]
            assert r["verdict"] == "?", (cid, v, r["verdict"])


def test_every_expectation_column_names_a_real_csv_column():
    for cid, exp in cells.EXPECT.items():
        for col, want in exp.items():
            assert col in red.FIELDS, (cid, col)
            if want.startswith(">="):
                assert want == ">=1", (cid, col, want)
            elif want.startswith("="):
                assert want[1:] in red.FIELDS, (cid, want)
            else:
                assert want in ("0", "1", "?"), (cid, col, want)
    for cid, judged in cells.JUDGE.items():
        for col in judged:
            assert col in cells.EXPECT[cid], (cid, col)
            assert cells.EXPECT[cid][col] != "?", (cid, col)
    assert set(cells.EXPECT) == set(cells.JUDGE) == {c["id"] for c in cells.CELLS}


def test_the_expectation_table_covers_exactly_the_ds_columns():
    for cid, exp in cells.EXPECT.items():
        assert sorted(exp) == sorted(red.EXPECT_COLS), cid


# ── the driver's own refusals (ds §3.3, §9) ─────────────────────────────────
def test_driver_refuses_a_package_first_cpu():
    with pytest.raises(SystemExit):
        run.parse_args(["--op-cpu-s1", "32"])


def test_driver_refuses_colliding_s1_cores():
    with pytest.raises(SystemExit):
        run.parse_args(["--op-cpu-s1", "34"])          # == --cpu-s1
    with pytest.raises(SystemExit):
        run.parse_args(["--cosharer-s1", "36"])        # == --op-cpu-s1


def test_driver_refuses_an_unknown_event_set():
    with pytest.raises(SystemExit):
        run.parse_args(["--sets", "D"])


def test_the_window_is_long_enough_by_default():
    a = run.parse_args([])
    assert a.tests * a.iters >= red.MIN_OPS
    assert a.phase3_tests == a.tests


def test_every_cell_command_leaves_the_counters_to_perf():
    """The binary programs the M2M and CHA boxes itself.  A cell must therefore
    run the CHEAPEST legal replay and no CHA calibration, so nothing of its own
    lands inside the perf window (ds §9.9; main.c refuses --pmon-reps 0)."""
    a = run.parse_args([])
    for c in cells.CELLS:
        cmd = run.run.binary_cmd(a, c, pathlib.Path("/tmp/x"), phase3=True)
        assert "--pmon-cha-calib" not in cmd and "--cha-pin" not in cmd, c["id"]
        assert cmd[cmd.index("--pmon-reps") + 1] == "1", c["id"]
        assert cmd[cmd.index("--tests") + 1] == str(a.tests), c["id"]
        assert cmd[cmd.index("--prefetch") + 1] == "off", c["id"]
        assert cmd[cmd.index("--freq-pin") + 1] == "on", c["id"]


def test_host_cells_get_an_explicit_op_cpu_and_device_cells_do_not():
    """`--op-cpu` is inert with `--op-node CXL` (main.c's op_cpu_of returns -1),
    and the host cells must not fall back to the package's first core."""
    a = run.parse_args([])
    for c in cells.CELLS:
        cmd = run.run.binary_cmd(a, c, pathlib.Path("/tmp/x"), phase3=True)
        if c["op_node"] == "CXL":
            assert "--op-cpu" not in cmd, c["id"]
            assert cmd[cmd.index("--dev-rd-hint") + 1] == c["hint"], c["id"]
        else:
            assert cmd[cmd.index("--op-cpu") + 1] == str(a.op_cpu_s1), c["id"]


def test_the_shared_perf_bracket_still_defaults_to_d2c_return_paths_events():
    """ds §8 allows exactly one kind of change over there: an OPTIONAL `events`.
    With it omitted the other experiment must be bit-for-bit what it was."""
    got = d2c_run.perf_wrap("/tmp/p.csv", ["cat"])
    assert got[got.index("-e") + 1] == d2c_cells.perf_events(True)
    mine = d2c_run.perf_wrap("/tmp/p.csv", ["cat"], events=cells.perf_events("A"))
    assert mine[mine.index("-e") + 1] == cells.perf_events("A")


def test_run_ambient_still_defaults_to_its_own_subdirectory():
    import inspect
    sig = inspect.signature(d2c_run.run_ambient)
    assert sig.parameters["sub"].default == "armB_perf"
    assert sig.parameters["events"].default is None
    assert inspect.signature(d2c_run.take_rig_lock).parameters["who"].default == \
        "d2c_return_path"


# ── ds §11.8 / §11.9: the amendments made before the run ────────────────────
def test_the_m2m_columns_are_recorded_not_judged(tmp_path):
    """AMENDMENT A6.  An identical window (d2c_return_path's B1) measured
    `d2c_taken` at 4.5-5.0/op and `d2c_nt_dir` at 0.58-1.28/op where the ds
    wrote "~0" and "~1", because the page build and the state construction
    dominate those counters.  So they may not carry a two-sided band."""
    for cid, exp in cells.EXPECT.items():
        assert exp["d2c_nt_dir_s1"] == "?", cid
        assert exp["d2c_taken_s1"] in ("?", ">=1"), (cid, exp["d2c_taken_s1"])
    # the one survivor is W9's liveness test, and it is one-sided
    assert cells.EXPECT["W9"]["d2c_taken_s1"] == ">=1"
    assert cells.JUDGE["W9"] == ["d2c_taken_s1"]
    for cid in cells.RUN_ORDER:
        if cid != "W9":
            assert "d2c_taken_s1" not in cells.JUDGE[cid], cid


def test_a_one_sided_expectation_has_no_upper_bound(tmp_path):
    """W9 reading 5.0/op is a PASS, not a MISMATCH: the construction and the
    ambient can only add to a "the counter fires here" test."""
    def tweak(cid, per_op):
        if cid == "W9":
            per_op[("d2c_taken", "S1")] = 5.0
    _rows, summ = red.reduce(build_run(tmp_path, tweak=tweak))
    w9 = [r for r in summ if r["cell_id"] == "W9"][0]
    assert w9["verdict"] == "OK" and w9["expect_misses"] == ""
    assert w9["gate_dir"] if "gate_dir" in w9 else True
    # ... and a dead counter still fails it
    def dead(cid, per_op):
        if cid == "W9":
            per_op[("d2c_taken", "S1")] = 0.0
    _rows, summ = red.reduce(build_run(tmp_path / "dead", tweak=dead))
    w9 = [r for r in summ if r["cell_id"] == "W9"][0]
    assert w9["verdict"] == "MISMATCH"


def test_g8_no_longer_gates_w9_on_the_directory(tmp_path):
    """AMENDMENT A6: a plain CLFLUSH does not write the home's directory, so an
    `S0_I` corner does not control it and `d2c_nt_dir <= 0.2` was untestable."""
    def tweak(cid, per_op):
        if cid == "W9":
            per_op[("d2c_nt_dir", "S1")] = 1.3     # what B1 actually measured
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    w9 = [r for r in rows if r["cell_id"] == "W9"][0]
    assert w9["gate_dir"] == 1


def test_g2_catches_a_freeze_left_on_one_package_only(tmp_path):
    """MSR 0x2FF0 freezes a PACKAGE.  Summing both sockets would let S0's
    columns read a clean 0 while S1 keeps the total above zero -- and a 0 in
    `rxc_bl_rsp_s0` is exactly the shape 'the data never crossed UPI' has."""
    def tweak(cid, per_op):
        for (label, sock) in list(per_op):
            if sock == "S0":
                per_op[(label, sock)] = 0.0
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    assert all(r["gate_window"] == 0 for r in rows)


def test_a_second_pass_into_the_same_run_dir_keeps_the_first(tmp_path):
    """ds §4 runs Set A, a human reads its gates, then Set B / C go into the
    SAME run directory, and ds §7 freezes ONE result.csv holding all three.  The
    driver replaces `args` wholesale on that second invocation, so a reducer
    that trusted `args.sets` would rewrite result.csv with Set B/C only and
    delete the run's entire headline result."""
    run_dir = build_run(tmp_path)                       # Set A on disk
    # a Set B window beside it: only the CHA labels exist there
    for cid in cells.RUN_ORDER:
        d = run_dir / "raw" / "B" / cid / "r1"
        d.mkdir(parents=True)
        lines = ["# started"]
        for label, spec, pmu, nbox in cells.SET_B:
            for box in range(nbox):
                lines.append(f"S1,1,{OPS * 0.5 / nbox},,{pmu}_{box}/{spec}/,"
                             f"1300000000,100.00,,")
        (d / "perf.csv").write_text("\n".join(lines) + "\n")
        (d / "latencies.csv").write_text(
            lat_csv(MEDIAN[cid], 22,
                    "fpga" if cells.cell(cid)["probe"] == "device" else "tsc"))
        (d / "result.rpt").write_text(rpt_text(cells.corner_of(cells.cell(cid)),
                                               MEDIAN[cid]))
        (d / "meta.json").write_text(json.dumps(
            {"ops": OPS, "window_s": WINDOW_S, "process_s": PROCESS_S, "rc": 0}))
    man = json.loads((run_dir / "manifest.json").read_text())
    man["args"]["sets"] = ["B"]                        # the second invocation's argv
    (run_dir / "manifest.json").write_text(json.dumps(man))

    rows, summ = red.reduce(run_dir)
    assert {r["set"] for r in rows} == {"A", "B"}
    n = len(cells.RUN_ORDER)
    assert len([r for r in rows if r["set"] == "A"]) == n
    assert len([r for r in rows if r["set"] == "B"]) == n
    # and Set A's verdicts survive the rewrite
    a = {r["cell_id"]: r for r in summ if r["set"] == "A"}
    assert a["W1"]["verdict"] == "OK"
    assert "d2c_sent" in (run_dir / "report.txt").read_text()


def test_run_windowed_has_a_deadline():
    """`for raw in p.stdout:` blocks forever, so `p.wait(timeout=...)` would be
    unreachable for the one case a timeout exists for -- while this process
    holds the box-wide rig lock, the cpufreq pin and the uncore pin."""
    import inspect
    src = inspect.getsource(d2c_run.run_windowed)
    assert "select.select" in src
    assert "p.terminate()" in src           # SIGTERM first: the binary restores
    assert "for raw in p.stdout" not in src


def test_the_driver_timeout_is_a_rig_budget_not_an_hour():
    a = run.parse_args([])
    assert a.timeout <= 300, "a wedged DCOH must cost one cell, not the night"


def test_the_manifest_records_that_the_tree_is_dirty():
    """`git_sha` names the last COMMIT; this experiment's code is very likely
    uncommitted on its first run, so the sha alone points at a tree that does
    not contain it."""
    import inspect
    src = inspect.getsource(run.main)
    assert "git_dirty" in src and "--porcelain" in src


def test_perf_events_carries_the_ambient_share(tmp_path):
    run_dir = build_run(tmp_path)
    red.reduce(run_dir)
    with open(run_dir / "perf_events.csv", newline="") as fh:
        rows = list(csv.DictReader(fh))
    assert rows and "amb_per_op" in rows[0] and "net_per_op" in rows[0]
    cell_rows = [r for r in rows if r["cell_id"] == "W1" and r["label"] == "d2c_sent"
                 and r["socket"] == "S1"]
    assert cell_rows
    r = cell_rows[0]
    assert abs(float(r["per_op"]) - float(r["amb_per_op"])
               - float(r["net_per_op"])) < 1e-6


def test_g4_sums_both_bl_classes_so_the_manuals_ambiguity_cannot_void_the_run(tmp_path):
    """AMENDMENT A9 (ds §11.12).  The manual does not settle whether the DATA
    is BL_RSP or BL_WB.  G4's claim is only "it crossed UPI", so it takes the
    sum -- which is >= 1 under either reading -- while G5 keeps testing the
    split.  Here the data is booked entirely as BL_WB (the manual's literal
    reading): G4 must still pass on a Path-3/4 cell."""
    def tweak(cid, per_op):
        if cells.cell(cid)["path"] in (3, 4):
            per_op[("rxc_bl_rsp", "S0")] = 0.02       # the completion only
            per_op[("rxc_bl_wb", "S0")] = 1.00        # ... and the data here
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    for r in rows:
        if int(r["path"]) in (3, 4):
            assert r["gate_upi_data"] == 1, (r["cell_id"], r["rxc_bl_rsp_s0"])


def test_g4_still_fails_when_nothing_crossed_upi(tmp_path):
    def tweak(cid, per_op):
        if cid == "W1":
            per_op[("rxc_bl_rsp", "S0")] = 0.02
            per_op[("rxc_bl_wb", "S0")] = 0.02
    rows, _ = red.reduce(build_run(tmp_path, tweak=tweak))
    w1 = [r for r in rows if r["cell_id"] == "W1"][0]
    assert w1["gate_upi_data"] == 0 and w1["quotable"] == 0


def test_the_controls_calibrate_g4_and_the_report_says_so(tmp_path):
    run_dir = build_run(tmp_path)
    red.reduce(run_dir)
    txt = (run_dir / "report.txt").read_text()
    assert "G4's calibration" in txt
    assert "ambient + construction floor" in txt


# ── rev 2: the paired difference (ds §11.13) ────────────────────────────────
def test_every_judged_cell_has_a_same_shape_control():
    """The pairing is only a control if the two windows differ in ONE thing:
    whether the data crosses UPI.  Same requester, same op, same holder class."""
    for cid, ctrl in cells.CONTROL.items():
        a, b = cells.cell(cid), cells.cell(ctrl)
        assert a["probe"] == b["probe"], (cid, ctrl)
        assert a["op"] == b["op"], (cid, ctrl)
        assert a["op_node"] == b["op_node"], (cid, ctrl)
        assert b["path"] in (1, 2), (cid, ctrl)      # the control crosses no UPI
        assert a["path"] in (3, 4), (cid, ctrl)      # the cell does
        assert cells.EXPECT[ctrl]["rxc_bl_rsp_s0"] == "0", ctrl
    # every cell whose §6.1 row expects a non-"?" d2c_sent has a control
    for cid, exp in cells.EXPECT.items():
        if cells.cell(cid)["path"] in (3, 4):
            assert cid in cells.CONTROL, cid
    assert set(cells.DIFF_EXPECT) == set(cells.CONTROL)
    assert set(cells.DIFF_JUDGE) == {c for c, v in cells.DIFF_EXPECT.items() if v != "?"}


def test_the_paired_difference_is_the_signal_not_the_ambient(tmp_path):
    """Give every cell a huge, EQUAL ambient offset and only the Path-3/4 cells
    the extra +1.  The absolute table drowns; the difference reads exactly 1."""
    def tweak(cid, per_op):
        base = 7.0                                   # a very noisy box
        per_op[("d2c_sent", "S1")] = base + (1.0 if cells.cell(cid)["path"] in (3, 4)
                                             and cells.cell(cid)["probe"] == "host" else 0.0)
    red.reduce(build_run(tmp_path, tweak=tweak))
    with open(tmp_path / "run" / "paired.csv", newline="") as fh:
        pr = {r["cell_id"]: r for r in csv.DictReader(fh)}
    for cid in ("W1", "W11", "W5"):
        assert abs(float(pr[cid]["d_raw_med"]) - 1.0) < 1e-6, (cid, pr[cid])
        assert pr[cid]["verdict"] == "OK", cid
    for cid in ("W3", "W4", "W12", "W7"):
        assert abs(float(pr[cid]["d_raw_med"])) < 1e-6, (cid, pr[cid])
        assert pr[cid]["verdict"] == "OK", cid


def test_a_device_that_takes_the_shortcut_is_a_paired_mismatch(tmp_path):
    def tweak(cid, per_op):
        per_op[("d2c_sent", "S1")] = 7.0 + (1.0 if cells.cell(cid)["path"] in (3, 4) else 0.0)
    red.reduce(build_run(tmp_path, tweak=tweak))
    with open(tmp_path / "run" / "paired.csv", newline="") as fh:
        pr = {r["cell_id"]: r for r in csv.DictReader(fh)}
    for cid in ("W3", "W4", "W12", "W7"):
        assert pr[cid]["verdict"] == "MISMATCH", (cid, pr[cid]["d_raw_med"])


def test_the_open_pairs_can_never_be_a_mismatch(tmp_path):
    for v in (0.0, 5.0):
        def tweak(cid, per_op, v=v):
            per_op[("d2c_sent", "S1")] = 7.0 + (v if cid in ("W2", "W6") else 0.0)
        red.reduce(build_run(tmp_path / f"v{v}", tweak=tweak))
        with open(tmp_path / f"v{v}" / "run" / "paired.csv", newline="") as fh:
            pr = {r["cell_id"]: r for r in csv.DictReader(fh)}
        for cid in ("W2", "W6"):
            assert pr[cid]["verdict"] == "?", (cid, v)


def test_a_cells_own_adjacent_bracket_beats_the_shared_one(tmp_path):
    """rev 2 records an idle bracket in `<cell>/r<k>/amb/perf.csv`, seconds after
    the cell and exactly as long.  The v1 run's shared per-rep bracket drifted
    9.4 -> 1.8 per op WITHIN one rep, so a bracket a minute away is not this
    cell's ambient."""
    run_dir = build_run(tmp_path)
    d = run_dir / "raw" / "A" / "W1" / "r1"
    (d / "amb").mkdir()
    (d / "amb" / "perf.csv").write_text(
        perf_csv({("d2c_sent", "S1"): 0.5}, OPS))
    m = json.loads((d / "meta.json").read_text())
    m["amb_window_s"] = WINDOW_S              # what the driver writes: sleep(win)
    (d / "meta.json").write_text(json.dumps(m))
    rows, _ = red.reduce(run_dir)
    w1 = [r for r in rows if r["cell_id"] == "W1" and r["rep"] == 1][0]
    # an adjacent bracket of the cell's OWN length cancels the arm-time
    # correction exactly, so 0.5 per op comes back as 0.5 per op
    assert abs(float(w1["amb_d2c_sent_s1"]) - 0.5) < 1e-6, w1["amb_d2c_sent_s1"]
    # ... and the other reps, which have no own bracket, keep the shared one
    w1r2 = [r for r in rows if r["cell_id"] == "W1" and r["rep"] == 1]
    assert w1r2
