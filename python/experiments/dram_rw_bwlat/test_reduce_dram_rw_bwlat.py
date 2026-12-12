"""End-to-end tests for the `dram_rw_bwlat` reducer, on a synthetic result.csv.

The reducer's own --selftest pins its pure helpers. This file pins the thing a
helper test cannot: that a whole file goes in and the right rows come out --
the identity refusal, the phase filter, the pass filter, the two reducer gates,
the parked cell's x = 0, the four-line completeness warning, and the tables the
run is read from.

THE HEADER IS READ OUT OF THE C SOURCE. `header()` expands `RW_CSV_HEADER` from
src/experiments/dram_rw_bwlat/rw_plan.h, splicing in `DB_CSV_HEADER` from
src/experiments/dram_bwlat/db_plan.h where the macro references it, so the
synthetic CSV cannot drift from the row the probe actually writes. A column
added or reordered on the C side is a schema bump, and this test is where the
drift shows up first.

Run by `make check` via `python3 -m pytest python -q`. pytest only; the figure
is not drawn here (matplotlib must never become a tests dependency).
"""

import csv
import importlib.util
import pathlib
import re

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
spec = importlib.util.spec_from_file_location(
    "reduce_dram_rw_bwlat", HERE / "reduce_dram_rw_bwlat.py")
red = importlib.util.module_from_spec(spec)
spec.loader.exec_module(red)


def _macro_body(src, name):
    m = re.search(r"#define %s\s*\\\n(.*?)\n\n" % name, src, re.S)
    assert m, f"{name} not found -- did the macro move or lose its blank line?"
    return m.group(1)


def _lits(text):
    return re.findall(r'"([^"]*)"', text)


def header():
    """The frozen header, read from the C source so the two cannot drift.

    RW_CSV_HEADER is three string-literal blocks with a bare DB_CSV_HEADER
    token in the middle; that token has to be expanded from db_plan.h or the
    result is 36 columns instead of 125."""
    rw = _macro_body(
        (ROOT / "src/experiments/dram_rw_bwlat/rw_plan.h").read_text(),
        "RW_CSV_HEADER")
    db = _macro_body(
        (ROOT / "src/experiments/dram_bwlat/db_plan.h").read_text(),
        "DB_CSV_HEADER")
    out = []
    for line in rw.split("\n"):
        if re.search(r"\bDB_CSV_HEADER\b", line):
            pre, post = line.split("DB_CSV_HEADER", 1)
            out += _lits(pre)
            out += _lits(db)
            out += _lits(post)
        else:
            out += _lits(line)
    return "".join(out).split(",")


COLS = header()
REL_CLI = red.REL_CLI


def test_the_header_is_the_frozen_125_column_schema():
    assert COLS[0] == "experiment" and COLS[1] == "rw_schema_version"
    assert COLS[-1] == "pmon_admitted"
    # rev 2's two independent direction axes, both present and distinct.
    assert "probe_dir" in COLS and "pressure_dir" in COLS
    assert "traffic_dir" not in COLS, (
        "rev 1's one ambiguous name is back; it meant the pressure's "
        "direction and would now be read as either axis")
    # The C side declares the width in three pieces; they must add up.
    rwh = (ROOT / "src/experiments/dram_rw_bwlat/rw_plan.h").read_text()
    dbh = (ROOT / "src/experiments/dram_bwlat/db_plan.h").read_text()
    nhead = int(re.search(r"#define RW_CSV_NADD_HEAD\s+(\d+)", rwh).group(1))
    ntail = int(re.search(r"#define RW_CSV_NADD_TAIL\s+(\d+)", rwh).group(1))
    ndb = int(re.search(r"#define DB_CSV_NCOL\s+(\d+)", dbh).group(1))
    assert len(COLS) == nhead + ndb + ntail == 125
    # `schema_version` is db_plan's block version and is NOT rw_schema_version.
    assert "schema_version" in COLS and COLS.index("schema_version") == nhead


def mkrow(**kw):
    r = {c: "" for c in COLS}
    r["experiment"] = red.EXPERIMENT_ID
    r["rw_schema_version"] = str(red.RW_SCHEMA_MIN)
    r["schema_version"] = "3"
    r["run_id"] = "t"
    r["figure"] = "path2"
    r["probe_dir"] = "read"
    r["pressure_dir"] = "read"
    r["curve_admitted"] = "1"
    r["pmon_admitted"] = "1"
    r["rep"] = "0"
    r["gate_mask"] = "0x0"
    r["pass_id"] = "ladder.base"
    r["requester_kind"] = "host_core"
    r["probe_requester_kind"] = "host_core"
    r["pressure_requester_kind"] = "host_core"
    r["pressure_completed_ops"] = "1000"
    r["phase_time_ns"] = "1e6"
    r["probe_core_khz"] = "3000"
    r["solo_interp_ns"] = "100"
    r["loaded_latency_ns"] = "110"
    r["opposite_gbps"] = "1.5"
    r.update({k: str(v) for k, v in kw.items()})
    if not r["panel"]:
        r["panel"] = (f'{r["figure"]}_probe_{r["probe_dir"]}'
                      f'_pressure_{r["pressure_dir"]}')
    if not r["x_witness"]:
        # The x witness follows the PRESSURE direction, never the probe's.
        r["x_witness"] = ("imc_cas_rd" if r["pressure_dir"] == "read"
                          else "imc_cas_wr")
    rel = REL_CLI.get(r["imc_rel"], r["imc_rel"])
    if not r["line_id"]:
        r["line_id"] = f"{r['probe_path']}-{rel}"
    # BOTH axes are in the id, each labelled (rw_cell_id in rw_plan.c). Without
    # that, a (write probe, read pressure) cell and a (read probe, write
    # pressure) cell would be ONE logical cell and the cross-pass join would
    # compare two different measurements.
    r["logical_cell_id"] = (f"{r['figure']}.probe_{r['probe_dir']}."
                            f"pressure_{r['pressure_dir']}."
                            f"{r['probe_path']}.{rel}."
                            f"{r['rate_level']}.r{r['rep']}")
    return r


def write(tmp, rows, cols=None):
    p = tmp / "result.csv"
    fields = cols or COLS
    with open(p, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow(r)
    return p


EVEN = "|".join(["0.2500"] * 4)
SKEW = "|".join(["0.4000", "0.2000", "0.2000", "0.2000"])


def base_rows(figure="path2", pressure_dir="read", path="IntraC"):
    rows = []
    for rep in range(3):
        for rel, y in (("same_imc", 20 + rep), ("different_imc", rep - 1)):
            rows.append(mkrow(figure=figure, pressure_dir=pressure_dir,
                              probe_path=path, imc_rel=rel,
                              rate_level="0.50", rep=rep,
                              pressure_cha_vector=EVEN,
                              pressure_dram_gbps="16.0",
                              delta_latency_ns=y))
    return rows


def full_figure_rows(figure="path2", pressure_dir="read"):
    """All four lines of one figure at one rung -- what a promotable panel
    looks like (ds 3.1)."""
    rows = []
    for path in red.FIG_PATHS[figure]:
        rows += base_rows(figure, pressure_dir, path)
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
    assert same["figure"] == "path2" and same["pressure_dir"] == "read"
    # line_id is the C side's word, taken as written, not re-derived.
    assert same["line_id"] == "IntraC-same"
    assert same["x_witness"] == "imc_cas_rd"
    assert same["opposite_gbps_med"] == 1.5


def test_a_c_side_gate_removes_the_row(tmp_path):
    rows = base_rows()
    rows[0]["gate_mask"] = "0x40"          # G_RATE
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    recs = red.summarise(got, red.apply_reducer_gates(got))
    same = [r for r in recs if r["imc_rel"] == "same_imc"][0]
    assert same["n_rep"] == 2, "a rejected cell must not reach the curve"


def test_a_new_gate_bit_removes_the_row(tmp_path):
    rows = base_rows()
    rows[0]["gate_mask"] = "0x1000"        # G_MEDIA_DIR
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    recs = red.summarise(got, red.apply_reducer_gates(got))
    same = [r for r in recs if r["imc_rel"] == "same_imc"][0]
    assert same["n_rep"] == 2, "a write cell without its CAS_WR never plots"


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


def test_a_write_row_and_a_read_row_of_the_same_cell_do_not_join(tmp_path):
    """`pressure_dir` is in the G_CHA_MATCH key. A read cell and a write cell of
    the same figure, path, rung and rep are two measurements, never the two
    arms of one -- joining them would fail a clean panel against another
    panel's pressure."""
    rows = base_rows(pressure_dir="read")
    wrows = base_rows(pressure_dir="write")
    for r in wrows:
        r["pressure_cha_vector"] = SKEW     # a whole different-looking panel
    write(tmp_path, rows + wrows)
    got = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(got)
    assert not any(extra[id(r)] for r in got), \
        "a read arm and a write arm are never compared to each other"
    recs = red.summarise(got, extra)
    assert len(recs) == 4, "two arms x two directions stay four separate lines"
    assert {(r["pressure_dir"], r["imc_rel"]) for r in recs} == {
        ("read", "same_imc"), ("read", "different_imc"),
        ("write", "same_imc"), ("write", "different_imc")}
    for r in recs:
        assert r["n_rep"] == 3


def test_the_skewed_arm_of_one_direction_leaves_the_other_alone(tmp_path):
    rows = base_rows(pressure_dir="read")
    rows[1]["pressure_cha_vector"] = SKEW       # read, diff arm, rep 0
    rows += base_rows(pressure_dir="write")      # a clean write panel beside it
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(got)
    flagged = [r for r in got if extra[id(r)] & red.G_CHA_MATCH]
    assert {r["pressure_dir"] for r in flagged} == {"read"}
    assert len(flagged) == 2


def test_phase_and_pass_filters(tmp_path):
    rows = base_rows()
    for rep, pid, y in (("7", "warmup.base", "999"),
                        ("8", "calib.base", "888"),
                        ("9", "ladder.queue", "777")):
        rows.append(mkrow(probe_path="IntraC", imc_rel="same_imc",
                          rate_level="0.50", rep=rep,
                          pressure_cha_vector=EVEN,
                          pressure_dram_gbps="16.0", delta_latency_ns=y,
                          pass_id=pid))
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(got)
    recs = red.summarise(got, extra)
    same = [r for r in recs if r["imc_rel"] == "same_imc"][0]
    assert same["n_rep"] == 3, "warmup, calib and the queue pass stay off the curve"
    # ...but they are still in the file the run is audited from.
    red.write_tables(str(tmp_path / "analysis"), got, extra, recs)
    gates = list(csv.DictReader(open(tmp_path / "analysis" / "gates.csv")))
    assert len(gates) == len(got), "gates.csv keeps EVERY cell, dropped or not"
    assert {g["phase"] for g in gates} == {"ladder", "warmup", "calib"}
    assert {g["pressure_dir"] for g in gates} == {"read"}
    pts = list(csv.DictReader(open(tmp_path / "analysis" / "points.csv")))
    assert len(pts) == len(recs), "points.csv holds only what enters a figure"


def test_a_parked_cell_sits_at_x_zero(tmp_path):
    """A parked cell issues no pressure op, so any bandwidth it measures is
    somebody else's. It belongs at x = 0 with the residual recorded."""
    rows = [mkrow(figure="path4", pressure_dir="write", probe_path="InterC",
                  imc_rel="same_imc", rate_level="parked", rep=r,
                  pressure_cha_vector="|".join(["0.0000"] * 4),
                  pressure_dram_gbps="3.2", delta_latency_ns="0.5")
            for r in range(3)]
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    recs = red.summarise(got, red.apply_reducer_gates(got))
    assert len(recs) == 1
    assert recs[0]["x_gbps_med"] == 0.0
    assert recs[0]["parked_residual_gbps"] == 3.2
    assert recs[0]["x_witness"] == "imc_cas_wr"


def test_a_parked_pair_is_not_judged_on_its_cha_vector(tmp_path):
    zero = "|".join(["0.0000"] * 4)
    rows = [mkrow(probe_path="IntraC", imc_rel=rel, rate_level="parked",
                  rep="0", pressure_cha_vector=zero,
                  pressure_dram_gbps="0.4", delta_latency_ns="0.1")
            for rel in ("same_imc", "different_imc")]
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(got)
    assert not any(extra.values()), "never asked is not failed"


def test_an_old_schema_is_refused(tmp_path):
    rows = base_rows()
    for r in rows:
        r["rw_schema_version"] = "3"
    write(tmp_path, rows)
    try:
        red.load(tmp_path / "result.csv")
    except SystemExit as e:
        assert "rw_schema_version" in str(e)
        assert red.EXPERIMENT_ID in str(e)
    else:
        raise AssertionError("an older schema must be refused, not reinterpreted")


def test_a_foreign_experiment_id_is_refused(tmp_path):
    rows = base_rows()
    for r in rows:
        r["experiment"] = "dram_rw_bwlat.p24.v2"
    write(tmp_path, rows)
    try:
        red.load(tmp_path / "result.csv")
    except SystemExit as e:
        assert "experiment" in str(e) and red.EXPERIMENT_ID in str(e)
    else:
        raise AssertionError("a different design's id must be refused")


def test_a_file_with_no_experiment_column_is_refused(tmp_path):
    """This is the withdrawn 2026-08-31 design's shape: it wrote NEITHER
    identity column, so it fails on absence (ds section 11)."""
    cols = [c for c in COLS if c not in ("experiment", "rw_schema_version")]
    write(tmp_path, base_rows(), cols=cols)
    try:
        red.load(tmp_path / "result.csv")
    except SystemExit as e:
        msg = str(e)
        assert "experiment" in msg and "rw_schema_version" in msg
        assert "WITHDRAWN" in msg.upper()
        assert "section 11" in msg
        assert red.DS_PATH in msg
    else:
        raise AssertionError("the withdrawn design's CSV must be refused")


def test_summary_text_names_every_failed_gate(tmp_path):
    rows = base_rows()
    rows[0]["gate_mask"] = "0x41"           # G_PATH | G_RATE
    rows[2]["gate_mask"] = "0x800"          # G_TOPOLOGY
    rows[4]["gate_mask"] = "0x1000"         # G_MEDIA_DIR
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(got)
    txt = red.summary_text(got, extra, red.summarise(got, extra))
    for name in ("G_PATH", "G_RATE", "G_TOPOLOGY", "G_MEDIA_DIR"):
        assert name in txt, name
    assert "ladder" in txt
    assert "cold-read" in txt.lower(), "the write panel's y must be spelled out"
    assert "x_witness" in txt


def test_the_four_line_warning_fires_when_a_line_is_missing(tmp_path):
    rows = full_figure_rows("path2", "read")
    rows = [r for r in rows if r["line_id"] != "InterD-diff"]
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(got)
    recs = red.summarise(got, extra)
    warn = red.missing_lines(recs)
    assert warn == [
        "path2_probe_read_pressure_read: 3/4 lines -- MISSING InterD-diff"
    ], warn
    txt = red.summary_text(got, extra, recs)
    assert "WARNING" in txt and "InterD-diff" in txt
    assert "NOT promotable" in txt


def test_a_complete_figure_raises_no_warning(tmp_path):
    write(tmp_path, full_figure_rows("path4", "write"))
    got = red.load(tmp_path / "result.csv")
    extra = red.apply_reducer_gates(got)
    recs = red.summarise(got, extra)
    assert red.missing_lines(recs) == []
    assert len(recs) == 4
    assert {r["line_id"] for r in recs} == set(red.FIG_LINES["path4"])
    assert "ok -- every panel" in red.summary_text(got, extra, recs)


def test_a_line_from_the_wrong_figure_is_named(tmp_path):
    """path4's lines may not appear in a path2 panel -- the legend allows
    exactly four names per figure."""
    rows = full_figure_rows("path2", "read")
    rows += base_rows("path2", "read", "InterCD")   # a path4 line, mislabelled
    write(tmp_path, rows)
    got = red.load(tmp_path / "result.csv")
    recs = red.summarise(got, red.apply_reducer_gates(got))
    warn = red.missing_lines(recs)
    assert any("not in this figure" in w and "InterCD-same" in w for w in warn), warn


def test_selftest_passes():
    assert red.selftest() == 0
