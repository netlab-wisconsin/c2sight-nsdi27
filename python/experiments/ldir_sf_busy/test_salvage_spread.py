"""salvage_spread.py and check_sfb.py: the two host-side tools of ldir_sf_busy
that read a run directory (ds 2026-08-21-ldir-sf-busy §2, §4.0, §10 item 11,
§5.3).  Pure file I/O, no root, no hardware.

Pins, in the order the experiment depends on them:

1. THE SCHEMA-4 COLUMN LIST IS READ FROM THE C HEADER, not copied.  Both
   tools write or read rows that `plot_sfb.py` and `extract_sfb.py` will
   consume, and a hand-copied column list is a second definition of a frozen
   schema.  The test checks the parse against the header directly, so a
   column added in C and not here fails HERE rather than at the figure.
2. THE SALVAGE'S ACCEPTANCE RULE.  A cell that is not `unrel`, or that
   tripped G1/G2, is REJECTED and named -- a salvaged curve made of cells
   that measured something else is worse than no curve.
3. THE RUNG-0 ALIGNMENT IS A REFUSAL.  Old data on a new y axis is the
   failure mode ds §10 item 11 exists to stop, so a drift over the tolerance
   must return non-zero and write nothing.
4. check_sfb.py's GATE TABLE covers every bit the probe can set.  A gate
   added to the C and not to the table would vanish from the report, and a
   run with a failing gate would read as clean.
"""
import csv
import json
import os
import pathlib
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import salvage_spread as sp                                      # noqa: E402
import check_sfb as ck                                           # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
SFB_H = REPO / "src/experiments/home_interference/hi_sfb.h"
PLAN_H = REPO / "src/experiments/home_interference/hi_plan.h"


def _c_header(path, macro):
    src = path.read_text()
    m = re.search(r"#define %s \\\n(.*?)\n\n" % macro, src, re.S)
    assert m, "%s not found in %s" % (macro, path)
    lit = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1)))
    return lit.replace("\\n", "").split(",")


def test_schema4_comes_from_the_c_header():
    cols = sp.schema4_columns()
    assert cols == _c_header(SFB_H, "HI_CSV4_HEADER")
    # ... and schema 4 really is schema 3 plus columns, in order.  That is
    # what lets one extractor read both, and it is the property a careless
    # edit to either header silently breaks.
    c3 = _c_header(PLAN_H, "HI_CSV3_HEADER")
    assert cols[:len(c3)] == c3
    assert cols[len(c3)] == "press_sf"


def _s3_row(**kw):
    c3 = _c_header(PLAN_H, "HI_CSV3_HEADER")
    r = {c: "" for c in c3}
    r.update({
        "schema_version": "3", "run_id": "ld", "row": "ldir_intraC",
        "rep": "0", "cell_seq": "0", "press_mode": "unrel", "press_op": "rd",
        "press_target_gib_s": "0.000", "press_achieved_gib_s": "0.0000",
        "co_p50_ns": "68.00", "solo_p50_ns": "67.90", "delta_p50_ns": "0.10",
        "fwd_per_hop": "0.95", "gate_flags": "0",
    })
    r.update(kw)
    return r


def _write_run(d, rows, header, manifest=None):
    d.mkdir(parents=True, exist_ok=True)
    with open(d / "result.csv", "w", newline="") as f:
        f.write(",".join(header) + "\n")
        for r in rows:
            f.write(",".join(r[c] for c in header) + "\n")
    json.dump(manifest if manifest is not None else {},
              open(d / "manifest.json", "w"))
    return d


def test_salvage_accepts_unrel_and_rejects_the_rest(tmp_path):
    c3 = _c_header(PLAN_H, "HI_CSV3_HEADER")
    rows = [
        _s3_row(cell_seq="0"),                                  # accepted
        _s3_row(cell_seq="1", press_target_gib_s="10.000",
                co_p50_ns="69.00"),                             # accepted
        _s3_row(cell_seq="2", press_mode="shared"),             # wrong mode
        _s3_row(cell_seq="3", gate_flags="512"),                # G1
        _s3_row(cell_seq="4", gate_flags="1024"),               # G2
    ]
    src = _write_run(tmp_path / "src", rows, c3)
    dst = tmp_path / "dst"
    rc = sp.main(["salvage_spread", "--dst", str(dst), str(src)])
    assert rc == 0

    out = dst / "sfb_intraC__fwd_home_spread"
    got = list(csv.DictReader(open(out / "result.csv")))
    assert [r["cell_seq"] for r in got] == ["0", "1"]
    # every row is re-labelled as a spread cell of the sfb row
    for r in got:
        assert r["schema_version"] == "4"
        assert r["row"] == "sfb_intraC"
        assert (r["press_sf"], r["press_owner"], r["cha_rel"]) == \
               ("fwd", "home", "spread")
        # and carries NONE of this experiment's per-CHA columns: that run
        # predates CHA X, and an empty cell is the honest answer
        for c in ("chaX_ins_per_s", "chaX_occ_per_ins", "rej_sf_victim_per_ins",
                  "sf_evict_per_s", "pmon_pass", "cha_x", "cha_y"):
            assert r[c] == "", c
    # the rejected cells are NAMED, not silently missing
    report = (out / "report.txt").read_text()
    assert "cell 2" in report and "cell 3" in report and "cell 4" in report
    man = json.load(open(out / "manifest.json"))
    assert man["cha_rel"] == "spread"
    assert man["salvaged_from"].endswith("src")
    assert "G1" in man["salvage_rule"] and "G2" in man["salvage_rule"]


def test_salvage_refuses_a_drifted_rung0(tmp_path):
    c3 = _c_header(PLAN_H, "HI_CSV3_HEADER")
    src = _write_run(tmp_path / "src", [_s3_row()], c3)
    # a "new" sfb run whose rung-0 latency is 10 % away
    c4 = _c_header(SFB_H, "HI_CSV4_HEADER")
    new_row = {c: "" for c in c4}
    new_row.update({"schema_version": "4", "row": "sfb_intraC",
                    "press_target_gib_s": "0.000", "co_p50_ns": "75.00"})
    new = _write_run(tmp_path / "new", [new_row], c4)

    dst = tmp_path / "dst"
    rc = sp.main(["salvage_spread", "--dst", str(dst), "--new", str(new),
                  str(src)])
    assert rc == 1                       # REFUSED, not warned about
    assert not (dst / "sfb_intraC__fwd_home_spread").exists()

    # ... and inside the tolerance it is accepted
    rc = sp.main(["salvage_spread", "--dst", str(dst), "--new", str(new),
                  "--tol", "0.2", str(src)])
    assert rc == 0
    man = json.load(open(dst / "sfb_intraC__fwd_home_spread" /
                         "manifest.json"))
    assert man["spread_align_ref_p50_ns"] == 75.0


def test_salvage_refuses_a_schema4_source(tmp_path):
    c4 = _c_header(SFB_H, "HI_CSV4_HEADER")
    r = {c: "" for c in c4}
    r.update({"schema_version": "4", "row": "sfb_intraC"})
    src = _write_run(tmp_path / "src", [r], c4)
    assert sp.main(["salvage_spread", "--dst", str(tmp_path / "d"),
                    str(src)]) == 1


def test_check_gate_table_covers_every_bit_the_probe_can_set():
    """A gate added to the C and not to check_sfb.py's table would vanish from
    the report, and a run with a failing gate would read as clean."""
    plan = PLAN_H.read_text()
    sfb = SFB_H.read_text()
    bits = {}
    for src in (plan, sfb):
        for name, val in re.findall(
                r"#define\s+(HI_(?:SFB_)?GATE_[A-Z0-9_]+)\s+(0x[0-9A-Fa-f]+)",
                src):
            bits[name] = int(val, 16)
    assert bits, "no gate bits found in the C headers"
    known = ck.FORGIVEN | sum(b for b, _, _ in ck.GATES)
    # The gdir/path1-only bits are not sfb gates and are deliberately absent;
    # every bit the sfb path can set must be covered.
    sfb_can_set = {
        "HI_GATE_SATURATED", "HI_GATE_FEW_SAMPLES", "HI_GATE_NO_RECOVERY",
        "HI_GATE_PARK_TIMEOUT", "HI_GATE_NO_FORWARD", "HI_GATE_HOLDER_LATE",
        "HI_GATE_PAIR_RATE", "HI_GATE_PAIR_TORN",
        "HI_SFB_GATE_PURITY", "HI_SFB_GATE_MAP", "HI_SFB_GATE_DIFF",
        "HI_SFB_GATE_PRESS_SELF", "HI_SFB_GATE_CONC", "HI_SFB_GATE_WALK",
        "HI_SFB_GATE_SAMPLES",
    }
    missing = [n for n in sfb_can_set
               if n in bits and not (known & bits[n])]
    assert not missing, "check_sfb.py's GATE table is missing %s" % missing
    # the names must not collide onto one bit either
    vals = [bits[n] for n in sfb_can_set if n in bits]
    assert len(vals) == len(set(vals))


def test_check_runs_end_to_end(tmp_path):
    """check_sfb.py must survive a real schema-4 directory and return 0 when
    every gate passed -- the campaign script branches on that exit code."""
    c4 = _c_header(SFB_H, "HI_CSV4_HEADER")
    rows = []
    for rel in ("same", "diff"):
        for u, p50 in ((0.0, 68.0), (10.0, 69.0)):
            r = {c: "" for c in c4}
            r.update({"schema_version": "4", "run_id": "x", "row": "sfb_intraC",
                      "rep": "0", "cell_seq": str(len(rows)),
                      "press_sf": "fwd", "press_owner": "home", "cha_rel": rel,
                      "cha_x": "7", "cha_y": "12", "pmon_pass": "1",
                      "press_target_gib_s": "%.3f" % u,
                      "press_achieved_gib_s": "%.4f" % u,
                      "co_p50_ns": "%.2f" % p50, "solo_p50_ns": "68.00",
                      "delta_p50_ns": "%.2f" % (p50 - 68.0),
                      "chaX_ins_per_s": "1000000.0", "gate_flags": "0"})
            rows.append(r)
    d = _write_run(tmp_path / "run", rows, c4,
                   {"sample_capture": "on", "samples_dropped": 0,
                    "uncore_pinned": True, "list_purity_min": 0.999})
    assert ck.main(["check_sfb", str(d)]) == 0

    # a run whose sample sink never armed must FAIL: the figure's p25/p75 are
    # sample-level quantiles and extract_sfb.py refuses such a run outright.
    json.dump({"sample_capture": "off:disk-low", "samples_dropped": 0,
               "uncore_pinned": True}, open(d / "manifest.json", "w"))
    assert ck.main(["check_sfb", str(d)]) == 1
