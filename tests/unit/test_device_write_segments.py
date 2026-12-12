"""tests/unit/test_device_write_segments.py -- the two breakdown figures'
frozen device-write bars (D8c).  Reads the frozen CSVs as text; no plotting.

What it pins: three device write bars per path, named by opcode; each bar's
SERIAL segments sum to its frozen model (a parallel = 1 strip never sums); the
anchor bar closes to 0; the two new segments carry the canon values and
nothing else; the twin figures agree on the push.  Since D8d (2026-09-03) the
Path-1 figure hangs Mem Wr under its WOWrInvF bars as a strip and draws the
ExtCmp round trip as a second CXL Cross on Path 1 only; the twin (Path 2 / 4)
still draws Mem Wr in-bar.  A wrong opcode->corner pairing is the silent
failure this exists to catch."""
import csv
import os

import pytest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
P1 = os.path.join(REPO, "doc/writing/plots/path1/breakdown/data/write_segments.csv")
P2 = os.path.join(REPO, "doc/writing/plots/path2/breakdown/data/i_write_segments.csv")
OPCODES = ("ItoMWr", "WOWrInvF", "RdOwnNoData")
HINT = {"ItoMWr": "nc_push", "WOWrInvF": "nc", "RdOwnNoData": "owned"}


def bars(path):
    out = {}
    with open(path, newline="") as fh:
        for r in csv.DictReader(fh):
            b = out.setdefault(r["bar"], dict(meta=r, segs={}, par={}))
            d = b["par"] if r.get("parallel") == "1" else b["segs"]
            d[r["bucket"]] = d.get(r["bucket"], 0.0) + float(r["ns"])
    return out


@pytest.mark.parametrize("path,paths", [(P1, (1, 3)), (P2, (2, 4))])
def test_three_device_bars_per_path(path, paths):
    b = bars(path)
    for p in paths:
        dev = [k for k, v in b.items() if int(v["meta"]["path"]) == p
               and v["meta"]["opcode"] in OPCODES]
        assert sorted(v["meta"]["opcode"] for v in (b[k] for k in dev)) == sorted(OPCODES), (p, dev)
        host = [k for k, v in b.items() if int(v["meta"]["path"]) == p
                and v["meta"]["opcode"] == "W"]
        assert len(host) == 1, (p, host)


@pytest.mark.parametrize("path", [P1, P2])
def test_segments_sum_to_model_and_corner_matches_opcode(path):
    for name, v in bars(path).items():
        m = v["meta"]
        assert abs(sum(v["segs"].values()) - float(m["model"])) < 1e-6, name
        assert name == f"{m['requester']} {m['opcode']}", name
        if m["opcode"] in OPCODES:
            assert m["corner"].endswith("CXL_W-" + HINT[m["opcode"]]), (name, m["corner"])
            assert m["frame"] == "device clock" if "frame" in m else True


@pytest.mark.parametrize("path", [P1, P2])
def test_new_segments_are_canon(path):
    for name, v in bars(path).items():
        op = v["meta"]["opcode"]
        if op == "WOWrInvF":
            mem = v["segs"].get("mem_wr", 0.0) + v["par"].get("mem_wr", 0.0)
            assert mem == 50.0 and v["segs"]["push"] == 56.0, name
            assert "hmc_install" not in v["segs"], name
            if path == P1:
                # D8d: Mem Wr is a strip on both Path-1/3 bars; the Path-1 bar
                # carries the ExtCmp round trip as a second CXL Cross (2 x 168)
                assert "mem_wr" in v["par"] and "mem_wr" not in v["segs"], name
                want_link = 336.0 if v["meta"]["path"] == "1" else 168.0
                assert v["segs"]["link"] == want_link, (name, v["segs"]["link"])
            else:
                assert "mem_wr" in v["segs"] and not v["par"], name
        elif op == "RdOwnNoData":
            assert v["segs"]["hmc_install"] == 85.0, name
            assert "push" not in v["segs"] and "mem_wr" not in v["segs"], name
        elif op == "ItoMWr":
            assert v["segs"]["push"] == 56.0, name
            assert "mem_wr" not in v["segs"] and "hmc_install" not in v["segs"], name
        # D8i (2026-09-03): the Path-1 figure's Path-3 device write bars carry
        # the GDir Update 50 (the far holder's write-back, canon event 11-12)
        # as a SERIAL segment; its Path-1 bars and the twin's bars do not.
        far = v["meta"]["path"] == "3" and path == P1 and op in OPCODES
        if far:
            assert v["segs"].get("gdir_upd") == 50.0, name
        else:
            assert "gdir_upd" not in v["segs"] and "gdir_upd" not in v["par"], name


def test_anchor_closes_and_twins_agree():
    p1, p2 = bars(P1), bars(P2)
    assert float(p1["InterD ItoMWr"]["meta"]["residual"]) == 0.0
    assert p1["InterD ItoMWr"]["segs"]["push"] == p2["InterD ItoMWr"]["segs"]["push"]
