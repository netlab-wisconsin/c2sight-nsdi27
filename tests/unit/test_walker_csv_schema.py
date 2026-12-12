"""Pin walker_probe's result.csv header (walker ds §10, frozen).  The probe
emits columns by position, so a header that drifts makes every reader
misalign without an error anywhere."""
import pathlib
import re

SRC = pathlib.Path(__file__).resolve().parents[2] / "src/experiments/device_cha_set_walker/walker_probe.c"
COLS = ("run_id,row,rep,phase,port,window_pa,target_cha,target_set,m,m_full,npivot,gray,len,loop,op,"
        "base_pa,golden_acc,hw_acc,acc_match,cnt,req_counter,resp_counter,status,cycles,"
        "cha_hit_ops,cha_other_max,cha_other_sum,cha_ia_ops,witness_ok,gate,note")


def test_header_frozen():
    text = SRC.read_text()
    m = re.search(r"#define WP_CSV_HEADER \\\n((?:\s*\"[^\"]*\"\s*\\?\n?)+)", text)
    assert m, "WP_CSV_HEADER not found"
    header = "".join(re.findall(r"\"([^\"]*)\"", m.group(1))).replace("\\n", "")
    assert header == COLS
    assert len(COLS.split(",")) == 31
