"""salvage_unrel.py: the schema-2 -> schema-3 salvage of the path1 v3 `none`
group (ds 2026-08-21-ldir-bwlat §4.1, §7).  Pure file I/O, no root.

Pins: the three per-cell acceptance checks, the column map, EMPTY (not zero)
for columns schema 2 never had, the manifest provenance keys, and that the
hardcoded SCHEMA3 list is byte-for-byte hi_plan.h's HI_CSV3_HEADER."""
import csv
import json
import os
import pathlib
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import salvage_unrel as su                                       # noqa: E402

REPO = pathlib.Path(__file__).resolve().parents[3]
PLAN_H = REPO / "src/experiments/home_interference/hi_plan.h"

S2_HEADER = (
    "schema_version,run_id,row,rep,cell_seq,group,"
    "victim_target_gib_s,victim_achieved_gib_s,"
    "interf_target_gib_s,interf_achieved_gib_s,interf_threads,"
    "interf_iters,interf_skipped,interf_covered_lines,interf_overruns,"
    "samples,dropped_samples,"
    "solo_p50_ns,solo_p95_ns,co_p50_ns,co_p95_ns,co_p99_ns,co_mean_ns,"
    "rec_p50_ns,delta_p50_ns,extent_used_frac,gate_flags,pf_0x1a4,"
    "cha_group,s0_e0,s0_e1,s0_e2,s0_e3,s1_e0,s1_e1,s1_e2,s1_e3,"
    "imc_rd_gib,imc_wr_gib,"
    "fwd_per_hop,holder_late_blocks,holder_share_kib,"
    "pair_achieved_gib_s,pair_stall_frac,"
    "vcore_set,vcore_e0,vcore_e1,vcore_e2,vcore_e3"
).split(",")


def _row(**kw):
    base = {c: "" for c in S2_HEADER}
    base.update({
        "schema_version": "2", "run_id": "p1_intraC", "row": "p1_intraC",
        "rep": "0", "cell_seq": "0", "group": "none",
        "victim_target_gib_s": "5.000", "victim_achieved_gib_s": "5.0081",
        "interf_target_gib_s": "0.000", "interf_achieved_gib_s": "0.0000",
        "samples": "57803", "dropped_samples": "28879",
        "solo_p50_ns": "89.75", "solo_p95_ns": "93.97",
        "co_p50_ns": "67.23", "co_p95_ns": "68.18", "co_p99_ns": "73.61",
        "co_mean_ns": "67.46", "rec_p50_ns": "90.44", "delta_p50_ns": "-22.52",
        "extent_used_frac": "0.528906", "gate_flags": "0", "pf_0x1a4": "47",
        "cha_group": "snoop", "imc_rd_gib": "2.2156", "imc_wr_gib": "2.0044",
        "fwd_per_hop": "0.9980", "holder_late_blocks": "0",
        "holder_share_kib": "372.4", "pair_achieved_gib_s": "5.0081",
        "pair_stall_frac": "0.0000", "vcore_set": "xsnp",
        "vcore_e0": "29534500", "vcore_e1": "1426", "vcore_e2": "25599",
        "vcore_e3": "2222",
    })
    base.update(kw)
    return base


def _make_src(tmp):
    src = tmp / "p1_intraC"
    src.mkdir()
    rows = [
        _row(cell_seq="0"),                                          # clean
        _row(cell_seq="1", gate_flags="1024"),                        # G2
        _row(cell_seq="2", interf_achieved_gib_s="0.5"),              # ran
        _row(cell_seq="3", group="unrel_rd", interf_achieved_gib_s="2.0"),
        _row(cell_seq="4", group="inwin_rd", interf_achieved_gib_s="2.0"),
    ]
    with open(src / "result.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=S2_HEADER, lineterminator="\n")
        w.writeheader()
        w.writerows(rows)
    (src / "manifest.json").write_text(json.dumps(
        {"l2f_row": 1, "tsc_per_ns": 2.0, "holder_threads": 11}))
    return src


def test_schema3_list_matches_hi_plan_h():
    got = su.schema3_from_header()
    assert got is not None, "HI_CSV3_HEADER not found in hi_plan.h"
    assert got == su.SCHEMA3


def test_salvage_accepts_only_clean_none_cells(tmp_path):
    src = _make_src(tmp_path)
    dst = tmp_path / "out"
    out_dir, ok, rej = su.salvage(str(src), str(dst))
    assert (ok, rej) == (1, 4)
    assert os.path.basename(out_dir) == "ldir_intraC_unrel"

    with open(os.path.join(out_dir, "result.csv")) as fh:
        rd = csv.DictReader(fh)
        assert rd.fieldnames == su.SCHEMA3
        rows = list(rd)
    assert len(rows) == 1
    r = rows[0]
    assert r["schema_version"] == "3"
    assert r["row"] == "ldir_intraC"
    assert r["press_mode"] == "unrel" and r["press_op"] == "rd"
    assert r["holder_mode"] == "once"
    assert r["press_target_gib_s"] == "5.000"
    assert r["press_achieved_gib_s"] == "5.0081"
    assert r["press_stall_frac"] == "0.0000"
    assert r["probe_samples"] == "57803" and r["probe_dropped"] == "28879"
    assert r["co_p50_ns"] == "67.23"
    assert r["fwd_per_hop"] == "0.9980"
    assert r["holder_cores"] == "11"
    assert r["press_cover"] == "0.0000"
    # schema 2 never had these: EMPTY, never a measured zero
    for c in ("co_p25_ns", "co_p75_ns", "fwd_frac_fwd", "fwd_frac_none",
              "fwd_frac_dram", "probe_achieved_gib_s", "holder_covered_lines",
              "imc_cas_rd_per_op", "imc_cas_rd_per_swept",
              "press_late_blocks", "press_dup_lines"):
        assert r[c] == "", c

    man = json.load(open(os.path.join(out_dir, "manifest.json")))
    assert man["salvaged_from"] == str(src)
    assert man["press_mode"] == "unrel"
    assert man["schema_version"] == 3
    assert man["source_row"] == "p1_intraC"
    assert man["tsc_per_ns"] == 2.0                 # source manifest kept

    rep = open(os.path.join(out_dir, "report.txt")).read()
    assert "cell 1 rep 0: rejected (gate 0x400)" in rep
    assert "cell 2 rep 0: rejected (interf_achieved_gib_s=0.5)" in rep
    assert "cell 3 rep 0: rejected (group=unrel_rd)" in rep
    assert "cell 4 rep 0: rejected (group=inwin_rd)" in rep
    assert "accepted 1, rejected 4" in rep


def test_salvage_refuses_a_non_l2f_run(tmp_path):
    src = _make_src(tmp_path)
    (src / "manifest.json").write_text(json.dumps({"l2f_row": 0}))
    try:
        su.salvage(str(src), str(tmp_path / "out"))
    except SystemExit as e:
        assert "l2f_row=0" in str(e)
    else:
        raise AssertionError("a non-l2f run was accepted")
