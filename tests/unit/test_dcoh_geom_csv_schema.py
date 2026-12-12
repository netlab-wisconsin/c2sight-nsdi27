"""Pin dcoh_geom_probe's result.csv header (spec 2026-08-24-dcoh-geometry-ds §7,
frozen, 23 columns).  The probe emits columns by position; a drifted header
misaligns every reader silently."""
import pathlib
import re

SRC = pathlib.Path(__file__).resolve().parents[2] / "src/experiments/dcoh_geometry/dcoh_geom_probe.c"
COLS = ("run_id,round,phase,hint,family,base_pa,masks,nlines,launch,lap,times,"
        "status,cycles,cycles_ovfl,req_counter,resp_counter,walk_cnt,walk_acc,acc_golden,"
        "t_op_ns,witness,prq_ins_sum,gate_flags")


def test_header_frozen():
    text = SRC.read_text()
    m = re.search(r"#define DG_CSV_HEADER \\\n((?:\s*\"[^\"]*\"\s*\\?\n?)+)", text)
    assert m, "DG_CSV_HEADER not found"
    header = "".join(re.findall(r"\"([^\"]*)\"", m.group(1))).replace("\\n", "")
    assert header == COLS
    assert len(COLS.split(",")) == 23
