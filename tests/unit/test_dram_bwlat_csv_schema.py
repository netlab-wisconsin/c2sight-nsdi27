"""Pin `dram_bwlat`'s frozen CSV schema from BOTH sides of the C source.

A frozen schema needs two lists pinned, not one: the header string and the row
writer's field sequence. They sit ~150 lines apart in db_plan.h/.c, and the
failure mode when only one gets a new column is that every field after it
shifts by one -- a CSV that still parses, still has plausible numbers, and is
wrong from that column on.

The reducer mirrors the same header, so it is pinned here too: a column the C
side writes and the reducer reads under another name is the same silent shift
one file further downstream.

pytest only. No numpy, no matplotlib -- tests/unit must pass on a laptop with
a fresh clone (tests/unit/README.md).
"""

import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]
PLAN_H = ROOT / "src/experiments/dram_bwlat/db_plan.h"
PLAN_C = ROOT / "src/experiments/dram_bwlat/db_plan.c"
REDUCER = ROOT / "python/experiments/dram_bwlat/reduce_dram_bwlat.py"


def header_columns():
    src = PLAN_H.read_text()
    m = re.search(r"#define DB_CSV_HEADER\s*\\\n(.*?)\n\n", src, re.S)
    assert m, "DB_CSV_HEADER not found in db_plan.h"
    body = m.group(1)
    parts = re.findall(r'"([^"]*)"', body)
    return "".join(parts).split(",")


def declared_ncol():
    m = re.search(r"#define DB_CSV_NCOL\s+(\d+)", PLAN_H.read_text())
    assert m, "DB_CSV_NCOL not found"
    return int(m.group(1))


def row_fmt_fields():
    """Count the fields db_row_fmt() emits.

    The writer is a run of APPEND(...) / APPEND_D(...) calls. The FIRST APPEND
    writes the leading field with no comma; every later APPEND carries exactly
    one leading comma, and every APPEND_D writes exactly one field (a value or
    an empty one). So the field count is the number of macro calls.
    """
    src = PLAN_C.read_text()
    body = src[src.index("int db_row_fmt("):src.index("int db_csv_count_fields(")]
    calls = re.findall(r"\n\s+APPEND(_D)?\(", body)
    return len(calls)


def test_header_matches_declared_column_count():
    cols = header_columns()
    assert len(cols) == declared_ncol(), (
        f"DB_CSV_HEADER has {len(cols)} columns but DB_CSV_NCOL says "
        f"{declared_ncol()}"
    )


def test_row_writer_matches_header():
    assert row_fmt_fields() == declared_ncol(), (
        f"db_row_fmt() emits {row_fmt_fields()} fields but DB_CSV_NCOL says "
        f"{declared_ncol()}; every column after the mismatch is shifted"
    )


def test_no_empty_or_duplicate_column_name():
    cols = header_columns()
    assert all(c for c in cols), "a column name is empty"
    dupes = {c for c in cols if cols.count(c) > 1}
    assert not dupes, f"duplicated column names: {sorted(dupes)}"


def test_ds_block_comes_first_and_in_ds_order():
    """ds section 7 names its columns in an order; they must be the first ones.

    The rest of the schema is this implementation's addition, which ds section 7
    permits ("at least contains"). Putting an addition in the middle would make
    the frozen block unreadable by anyone following the spec.
    """
    ds = [
        "run_id", "logical_cell_id", "rep", "probe_path", "requester_kind",
        "requester_socket", "home_socket", "imc_rel", "imc_box_m",
        "pressure_imc_box", "common_cha_set", "probe_cha_vector",
        "pressure_cha_vector", "rate_level", "target_dram_gbps",
        "pressure_dram_gbps", "pressure_completed_ops", "phase_time_ns",
        "net_dir_lookup", "net_hitme_hit", "net_imc_cas_rd", "net_m2m_reads",
        "solo_before_ns", "loaded_latency_ns", "solo_after_ns",
        "solo_interp_ns", "delta_latency_ns", "device_cmds", "device_bstat",
        "device_dcoh", "gate_mask", "admitted", "reject_reason",
    ]
    cols = header_columns()
    assert cols[0] == "schema_version", "schema_version leads the row"
    assert cols[1:1 + len(ds)] == ds, (
        "ds section 7's column list must follow schema_version verbatim and in "
        f"order; got {cols[1:1 + len(ds)]}"
    )


def test_no_sibling_experiment_vocabulary():
    """`SS`/`SD`/`DS`/`DD` and `loc_rel` belong to cha_imc_bottleneck.

    The two experiments write into two different result owners over the same
    address model. A column or a value that parses in both is how their CSVs
    would be merged by accident.
    """
    cols = header_columns()
    assert "loc_rel" not in cols and "cha_mode" not in cols
    for bad in ("SS", "SD", "DS", "DD"):
        assert bad not in cols


def test_reducer_mirrors_the_columns_it_reads():
    src = REDUCER.read_text()
    cols = set(header_columns())
    # Every quoted r["..."] lookup in the reducer must name a real column.
    for name in set(re.findall(r'r\["([a-z0-9_]+)"\]', src)):
        assert name in cols, f"the reducer reads a column the C side never writes: {name}"


def test_reducer_gate_table_mirrors_the_c_bits():
    c_bits = dict(
        (int(v, 16), n)
        for n, v in re.findall(r"#define (DB_G_[A-Z_]+)\s+(0x[0-9a-fA-F]+)u",
                               PLAN_H.read_text())
        if n != "DB_G_ALL"
    )
    py_bits = dict(
        (int(v, 16), "DB_" + n[2:] if not n.startswith("G_") else "DB_" + n)
        for v, n in re.findall(r"\((0x[0-9a-fA-F]+), \"(G_[A-Z_]+)\"\)", REDUCER.read_text())
    )
    assert set(c_bits) == set(py_bits), (
        f"gate bit values differ: C has {sorted(map(hex, c_bits))}, "
        f"the reducer has {sorted(map(hex, py_bits))}"
    )
    for bit, cname in c_bits.items():
        assert py_bits[bit] == cname, (
            f"bit {hex(bit)} is {cname} in C and {py_bits[bit]} in the reducer"
        )
