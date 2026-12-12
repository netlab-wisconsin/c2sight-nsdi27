#!/usr/bin/env python3
"""cells.py -- the tl_smoke cell table, frozen.

Design: doc/specs/2026-09-08-tl-smoke-ds.zh.md section 4.1 (the 28 cells plus
the two block-C floors CF1/CF2).  Results:
doc/opened_issues/track_less_trace_sim/README.md section 6.1.

Two name spaces meet here and must not be confused:

  `corner`      the run DIRECTORY key, which is the five-axis corner name with
                the device hint appended -- `S1.S0_I.CXL_R-shared`.  This is
                what breakdown_tor_residency/run_v1.py:corner_of() builds and
                what log/breakdown_tor_residency/<run>/raw/<corner>/ is called.
  `corner_axes` the same string without the hint -- `S1.S0_I.CXL_R`.  This is
                the only form L2 corner_parse() accepts (include/coherence/
                corner.h: parse_op() takes R|W|F|FH|FD, not "R-shared").

stdlib only; this module is imported by the reducer, the model driver, the
comparator and two tests/unit tests.
"""

# ---------------------------------------------------------------- block A ---
# One row per cold-line single-shot cell.  Fields:
#   id, block, home_sock, start_node, start_state, op_node, op, dev_hint,
#   flow, policy, trace, nc_push, src, role
# `home_sock` is the MACHINE spelling (S1 = LS, S0 = RS); `home` below is the
# model's DISPLAY spelling, which is what `tl_sim --home` takes.
#
# The trace -> opcode mapping is ds section 4.1 and is re-checked by G3:
#   R  + nc          -> RdCurr        W 8  + c          -> RdOwn
#   R  + c           -> RdShared      W 64 + c          -> RdOwnNoData
#   W 64 + nc        -> WOWrInvF      W 64 + nc + push  -> ItoMWr

_R8  = "X 64 R 0x0 0x1000 8"
_W8  = "X 64 W 0x0 0x1000 8"
_W64 = "X 64 W 0x0 0x1000 64"

_BLOCK_A = [
    # id     home  start op    hint       flow                policy trace  push src
    ("A1",  "S1", "S0_I", "CXL_R", "nc",      "rdcurr_near",       "nc", _R8,  0, "rig"),
    ("A2",  "S1", "S0_I", "CXL_R", "shared",  "rdshared_near",     "c",  _R8,  0, "disk"),
    ("A3",  "S1", "S0_I", "CXL_R", "owned",   "rdown_near",        "c",  _W8,  0, "disk"),
    ("A4",  "S1", "S0_I", "CXL_W", "owned",   "rdownnodata_near",  "c",  _W64, 0, "disk"),
    ("A5",  "S1", "S0_I", "CXL_W", "nc",      "wowrinvf_near",     "nc", _W64, 0, "disk"),
    ("A6",  "S1", "S0_I", "CXL_W", "nc_push", "itomwr_near",       "nc", _W64, 1, "disk"),
    ("A7",  "S0", "S0_I", "CXL_R", "nc",      "rdcurr_far",        "nc", _R8,  0, "rig"),
    ("A8",  "S0", "S0_I", "CXL_R", "shared",  "rdshared_far",      "c",  _R8,  0, "disk"),
    ("A9",  "S0", "S0_I", "CXL_R", "owned",   "rdown_far",         "c",  _W8,  0, "disk"),
    ("A10", "S0", "S0_I", "CXL_W", "owned",   "rdownnodata_far",   "c",  _W64, 0, "disk"),
    ("A11", "S0", "S0_I", "CXL_W", "nc",      "wowrinvf_far",      "nc", _W64, 0, "disk"),
    ("A12", "S0", "S0_I", "CXL_W", "nc_push", "itomwr_far",        "nc", _W64, 1, "disk"),
]

# The floor twins and the host controls carry no model side at all: the
# synthetic trace touches every line once, so the model has no device-cache hit
# (ds blind spot 12), and the model's requester is always the device.
_BLOCK_A_NOMODEL = [
    ("F1", "S1", "CXL_E", "CXL_R", "nc",   "floor",        "disk"),
    ("F2", "S0", "CXL_E", "CXL_R", "nc",   "floor",        "rig"),
    ("H1", "S1", "S0_I",  "S1_R",  None,   "host_control", "disk"),
    ("H2", "S0", "S0_I",  "S1_R",  None,   "host_control", "disk"),
]

# ---------------------------------------------------------------- block C ---
# The SF witness.  The device touches a cold line with `dev_start_hint` (that is
# CONSTRUCTION), then an S0 core reads the same line (that is the TIMED op).
# `sf_predict` is the model's prophecy, taken from the block-A flow of the same
# hint: 1 = the flow inserts an SF entry at LS, 0 = it does not.
# C1/C5/C6 share one corner string and differ only in the hint, so the cell key
# is `<corner>@<dev_start_hint>` (ds section 4.1).
_BLOCK_C = [
    # id     home  start_state  dev_start_hint  twin flow            sf_predict
    ("C1",  "S1", "CXL_I", "nc",         "rdcurr_near",      0),
    ("C2",  "S1", "CXL_S", "shared",     "rdshared_near",    1),
    ("C3",  "S1", "CXL_E", "owned",      "rdown_near",       1),
    ("C4",  "S1", "CXL_M", "wr-owned",   "rdownnodata_near", 1),
    ("C5",  "S1", "CXL_I", "wr-nc",      "wowrinvf_near",    0),
    ("C6",  "S1", "CXL_I", "wr-nc_push", "itomwr_near",      0),
    ("C7",  "S0", "CXL_I", "nc",         "rdcurr_far",       0),
    ("C8",  "S0", "CXL_S", "shared",     "rdshared_far",     1),
    ("C9",  "S0", "CXL_E", "owned",      "rdown_far",        1),
    ("C10", "S0", "CXL_M", "wr-owned",   "rdownnodata_far",  1),
    ("C11", "S0", "CXL_I", "wr-nc",      "wowrinvf_far",     0),
    ("C12", "S0", "CXL_I", "wr-nc_push", "itomwr_far",       0),
]

# block C's own floor: an S0 core reads a cold line the device never touched.
_BLOCK_C_FLOOR = [
    ("CF1", "S1", "S0_I", "S0_R"),
    ("CF2", "S0", "S0_I", "S0_R"),
]

HOME_DISPLAY = {"S1": "LS", "S0": "RS"}      # machine -> the model's --home
OTHER_SOCK = {"S1": "S0", "S0": "S1"}
REQ_SOCK = "S1"                              # the device always sits on LS


def _cell(**kw):
    d = dict(id=None, block=None, corner=None, corner_axes=None, dev_hint=None,
             dev_start_hint=None, flow=None, policy=None, trace=None, nc_push=0,
             home_sock=None, home=None, other_sock=None, req_sock=REQ_SOCK,
             src=None, role=None, has_model=False, sf_predict=None, twin_flow=None,
             key=None)
    d.update(kw)
    return d


def _mk(home_sock, start, op_tail, hint):
    axes = f"{home_sock}.{start}.{op_tail}"
    corner = axes + (f"-{hint}" if hint else "")
    return corner, axes


def all_cells():
    """The 28 ds cells plus CF1/CF2, in ds order.  A list of dicts."""
    out = []
    for cid, home, start, op_tail, hint, flow, policy, trace, push, src in _BLOCK_A:
        corner, axes = _mk(home, start, op_tail, hint)
        out.append(_cell(id=cid, block="A", corner=corner, corner_axes=axes, dev_hint=hint,
                         flow=flow, policy=policy, trace=trace, nc_push=push,
                         home_sock=home, home=HOME_DISPLAY[home], other_sock=OTHER_SOCK[home],
                         src=src, role="device", has_model=True, key=corner))
    for cid, home, start, op_tail, hint, role, src in _BLOCK_A_NOMODEL:
        corner, axes = _mk(home, start, op_tail, hint)
        out.append(_cell(id=cid, block="A", corner=corner, corner_axes=axes, dev_hint=hint,
                         home_sock=home, home=HOME_DISPLAY[home], other_sock=OTHER_SOCK[home],
                         src=src, role=role, has_model=False, key=corner))
    for cid, home, start_state, hint, twin, pred in _BLOCK_C:
        corner, axes = _mk(home, start_state, "S0_R", None)
        out.append(_cell(id=cid, block="C", corner=corner, corner_axes=axes,
                         dev_start_hint=hint, twin_flow=twin, sf_predict=pred,
                         home_sock=home, home=HOME_DISPLAY[home], other_sock=OTHER_SOCK[home],
                         src="rig", role="sf_witness", has_model=False,
                         key=f"{corner}@{hint}"))
    for cid, home, start, op_tail in _BLOCK_C_FLOOR:
        corner, axes = _mk(home, start, op_tail, None)
        out.append(_cell(id=cid, block="C", corner=corner, corner_axes=axes,
                         home_sock=home, home=HOME_DISPLAY[home], other_sock=OTHER_SOCK[home],
                         src="rig", role="floor", has_model=False, key=corner))
    return out


def by_id():
    return {c["id"]: c for c in all_cells()}


def model_cells():
    """The 12 block-A device cells -- the only ones tl_sim can reproduce."""
    return [c for c in all_cells() if c["has_model"]]


def site_socket(cell, site):
    """Which socket's calibrated-CHA column a site reads on this cell.

    near home: req_cha == home_cha == S1, other_cha == S0.
    far  home: req_cha == other_cha == S1, home_cha == S0.
    """
    if site in ("req_cha",):
        return cell["req_sock"]
    if site in ("home_cha", "home_imc"):
        return cell["home_sock"]
    if site == "other_cha":
        return cell["other_sock"]
    if site == "na":
        return "na"
    raise KeyError(site)


SITES = ("req_cha", "home_cha", "other_cha", "home_imc")

# The floor twin for a cell, by home (ds section 5.2 / section 4.1).  F2 is a
# `rig` cell, so a Phase A far cell falls back to F1 and every row it floors
# carries `floor_from_near` in gate_flags.
FLOOR_OF = {("A", "S1"): "F1", ("A", "S0"): "F2",
            ("C", "S1"): "CF1", ("C", "S0"): "CF2"}
FLOOR_FALLBACK = {"F2": "F1", "CF2": "CF1"}

if __name__ == "__main__":
    cs = all_cells()
    print(f"{len(cs)} cells ({sum(1 for c in cs if c['has_model'])} with a model side)")
    for c in cs:
        print(f"  {c['id']:<4} {c['block']}  {c['key']:<34} src={c['src']:<4} "
              f"flow={c['flow'] or '-':<18} role={c['role']}")
