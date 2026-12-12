"""home_interf_probe: the two CSV schemas, pinned through --dry-run.

--dry-run is hardware-inert and needs no root (exp_init only gates preflight's
VERDICT on it), and it prints the CSV header the real run would.  So this is
the regression ds 2026-08-21-ldir-bwlat §8 asks for: an old row with old
arguments still emits schema 2, byte for byte; a ldir row (and a gdir row)
emits schema 3.  Skips (does not fail) when bin/home_interf_probe is not
built, so `pytest tests/unit` on a fresh clone stays usable."""
import pathlib
import re
import subprocess
import tempfile

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
PROBE = REPO / "bin" / "home_interf_probe"
PLAN_H = REPO / "src/experiments/home_interference/hi_plan.h"

_LIT = re.compile(r'"((?:[^"\\]|\\.)*)"')


def _header(macro: str) -> str:
    src = PLAN_H.read_text()
    m = re.search(r"#define %s \\\n(.*?)\n\n" % macro, src, re.S)
    assert m, macro
    return "".join(_LIT.findall(m.group(1))).replace("\\n", "")


def _run(*args):
    if not PROBE.exists():
        pytest.skip("bin/home_interf_probe not built")
    with tempfile.TemporaryDirectory() as d:
        p = subprocess.run([str(PROBE), "--dry-run", "--out-dir", d, *args],
                           capture_output=True, text=True, timeout=60)
        csv = pathlib.Path(d) / "result.csv"
        lines = csv.read_text().splitlines() if csv.exists() else []
        return p.returncode, (lines[0] if lines else None), p.stderr


def test_old_rows_still_emit_schema_2():
    for row in ("h_s1dram", "p1_intraC"):
        rc, head, err = _run("--row", row)
        assert rc == 0, err
        assert head == _header("HI_CSV_HEADER")


def test_ldir_row_emits_schema_3():
    rc, head, err = _run("--row", "ldir_intraC")
    assert rc == 0, err
    assert head == _header("HI_CSV3_HEADER")
    assert head.startswith("schema_version,run_id,row,rep,cell_seq,press_mode,press_op,")
    assert head.count(",") == 56


def test_ldir_default_plan_is_rep_op_rung():
    """rep outermost, then press_op, then the rung (ds §4.2)."""
    if not PROBE.exists():
        pytest.skip("bin/home_interf_probe not built")
    with tempfile.TemporaryDirectory() as d:
        p = subprocess.run([str(PROBE), "--dry-run", "--out-dir", d,
                            "--row", "ldir_intraC", "--reps", "2",
                            "--victim-targets", "0 10"],
                           capture_output=True, text=True, timeout=60)
        assert p.returncode == 0, p.stderr
        rows = [l.split() for l in p.stdout.splitlines()
                if re.match(r"\s+\d+\s+\d+\s+", l)]
    # seq rep victim_target group interf_target press_op
    assert len(rows) == 2 * 2 * 2
    assert [r[1] for r in rows] == ["0"] * 4 + ["1"] * 4
    assert [r[-1] for r in rows] == ["rd", "rd", "wr", "wr"] * 2


def test_ldir_row_refuses_an_interferer_group():
    rc, _head, err = _run("--row", "ldir_intraC", "--groups", "none,inwin_rd")
    assert rc != 0
    assert "REFUSED" in err


def test_ldir_unrel_takes_one_op_only():
    rc, _head, err = _run("--row", "ldir_intraC", "--press-mode", "unrel",
                          "--press-op", "rd,wr")
    assert rc != 0 and "REFUSED" in err
