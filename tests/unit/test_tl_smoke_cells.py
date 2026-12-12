"""Pin the tl_smoke cell table against the two vocabularies it borrows.

Design: doc/specs/2026-09-08-tl-smoke-ds.zh.md section 8 ("code landing sites").

A cell name that L2 `corner` cannot parse, or a flow name the C model does not
have, is a typo that would not show up until a rig run refused -- or, worse,
until a run produced a directory nobody reads.  Both are cheap to catch here.

No hardware, no root.  pytest only, stdlib only (tests/unit/README.md).
"""

import importlib.util
import json
import pathlib
import re
import subprocess

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
SMOKE = REPO / "python/experiments/track_less_trace_sim/smoke"
CORNER_C = REPO / "src/coherence/corner.c"
FLOWS_BIN = REPO / "bin/tl_flows_test"


def _load(name):
    spec = importlib.util.spec_from_file_location(name, SMOKE / f"{name}.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


cells = _load("cells")


def l2_tokens():
    """The token sets L2 corner_parse() accepts, scraped from its own source.

    Scraped rather than copied: if src/coherence/corner.c gains or loses a
    token, this test follows it instead of quietly disagreeing with it.
    """
    src = CORNER_C.read_text()
    out = {}
    for fn in ("parse_home", "parse_node", "parse_state", "parse_op"):
        m = re.search(r"int %s\(const char\*s,\s*\w+\*o\)\s*\{(.*?)\n\}" % fn, src, re.S)
        if m is None:                                   # the one-line form
            m = re.search(r"int %s\(const char\*s,\s*\w+\*o\)\s*\{(.*)$" % fn, src, re.M)
        out[fn] = set(re.findall(r'strcmp\(s,"([^"]+)"\)', m.group(1)))
        assert out[fn], fn
    return out


def corner_parse(name, tok):
    """corner_parse()'s own splitting: two '.', then the LAST '_' of each half."""
    parts = name.split(".")
    if len(parts) != 3:
        return None
    home, start, op = parts
    if "_" not in start or "_" not in op:
        return None
    sn, ss = start.rsplit("_", 1)
    on, oo = op.rsplit("_", 1)
    if home not in tok["parse_home"] or sn not in tok["parse_node"]:
        return None
    if ss not in tok["parse_state"] or on not in tok["parse_node"]:
        return None
    if oo not in tok["parse_op"]:
        return None
    return home, sn, ss, on, oo


def test_every_corner_parses_in_l2_vocabulary():
    tok = l2_tokens()
    for c in cells.all_cells():
        assert corner_parse(c["corner_axes"], tok) is not None, \
            f"{c['id']}: {c['corner_axes']} is not an L2 corner"


def test_hint_lives_outside_the_corner_string():
    """`S1.S0_I.CXL_R-shared` is a run DIRECTORY name, not a corner: L2's
    parse_op() takes R|W|F|FH|FD and would reject `R-shared`."""
    tok = l2_tokens()
    for c in cells.all_cells():
        if c["dev_hint"]:
            assert c["corner"].endswith("-" + c["dev_hint"])
            assert corner_parse(c["corner"], tok) is None, c["corner"]


def test_cell_ids_and_keys_are_unique():
    cs = cells.all_cells()
    assert len(cs) == 30, [c["id"] for c in cs]          # ds 28 cells + CF1/CF2
    assert len({c["id"] for c in cs}) == 30
    assert len({c["key"] for c in cs}) == 30, "C1/C5/C6 must differ by @dev_start_hint"
    assert len([c for c in cs if c["has_model"]]) == 12


def test_block_c_start_state_matches_its_hint():
    """A `c` hint leaves the device holding the line, an `nc` hint does not, so
    the corner's start_state and the model's sf_insert prophecy must agree."""
    for c in cells.all_cells():
        if c["block"] != "C" or c["role"] != "sf_witness":
            continue
        state = c["corner_axes"].split(".")[1].split("_", 1)[1]
        if c["sf_predict"] == 0:
            assert state == "I", (c["id"], state)
        else:
            assert state in ("S", "E", "M"), (c["id"], state)


@pytest.mark.skipif(not FLOWS_BIN.exists(), reason="bin/tl_flows_test is not built")
def test_every_flow_name_exists_in_the_c_model():
    dump = json.loads(subprocess.run([str(FLOWS_BIN), "--dump"], cwd=REPO,
                                     capture_output=True, text=True, check=True).stdout)
    have = {f["flow_id"] for f in dump["flows"]}
    for c in cells.all_cells():
        if c["flow"]:
            assert c["flow"] in have, f"{c['id']}: no flow {c['flow']}"
    for c in cells.all_cells():
        if c["twin_flow"]:
            assert c["twin_flow"] in have, f"{c['id']}: no twin flow {c['twin_flow']}"


@pytest.mark.skipif(not FLOWS_BIN.exists(), reason="bin/tl_flows_test is not built")
def test_flow_matches_the_trace_and_policy_the_cell_asks_for():
    """ds section 4.1's mapping rule, checked against the flow table's own
    `match` block: R+nc -> RdCurr, R+c -> RdShared, W 8+c -> RdOwn,
    W 64+c -> RdOwnNoData, W 64+nc -> WOWrInvF, +push -> ItoMWr."""
    dump = json.loads(subprocess.run([str(FLOWS_BIN), "--dump"], cwd=REPO,
                                     capture_output=True, text=True, check=True).stdout)
    by = {f["flow_id"]: f for f in dump["flows"]}
    expect = {("R", 8, "nc", 0): "RdCurr", ("R", 8, "c", 0): "RdShared",
              ("W", 8, "c", 0): "RdOwn", ("W", 64, "c", 0): "RdOwnNoData",
              ("W", 64, "nc", 0): "WOWrInvF", ("W", 64, "nc", 1): "ItoMWr"}
    for c in cells.model_cells():
        tok = c["trace"].split()
        op, size = tok[2], int(tok[5])
        want = expect[(op, size, c["policy"], c["nc_push"])]
        assert by[c["flow"]]["match"]["opcode"] == want, (c["id"], c["flow"], want)
        assert by[c["flow"]]["match"]["home"] == c["home"], (c["id"], c["flow"])
