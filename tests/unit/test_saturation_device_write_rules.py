"""tests/unit/test_saturation_device_write_rules.py -- the four saturation
figures' device write rules, frozen by opcode.  Text only, no plotting."""
import csv
import os

import pytest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
P2 = os.path.join(REPO, "doc/writing/plots/path2/saturation/data/device_ceiling_wr.csv")
P1 = os.path.join(REPO, "doc/writing/plots/path1/saturation/data/device_marks_wr.csv")
HINT = {"nc_push": "ItoMWr", "nc": "WOWrInvF", "owned": "RdOwnNoData"}


def rows(p):
    with open(p, newline="") as fh:
        return list(csv.DictReader(fh))


def test_path2_path4_three_hints_per_home():
    r = rows(P2)
    for home in ("LS DRAM", "RS DRAM"):
        hints = sorted(x["hint"] for x in r if x["path"] == home)
        assert hints == sorted(HINT), (home, hints)
    for x in r:
        assert x["hint_label"].startswith(x["hint"]) and HINT[x["hint"]] in x["hint_label"]
        assert abs(float(x["gbs_median"]) - float(x["mops_median"]) * 0.064) < 0.02
        assert x["ports"] == "2"


def test_path1_path3_three_opcodes_on_shard():
    r = [x for x in rows(P1) if x["placement"] == "shard"]
    for series in ("InterD", "InterC/D"):
        ops = sorted(x["opcode"] for x in r if x["series"] == series)
        assert ops == sorted(HINT.values()), (series, ops)
