"""llc_breakdown_counters: reducer gates and the G-L0 check -- synthetic data.

Design: doc/specs/2026-09-11-llc-breakdown-counters-ds.zh.md (s5.2 G-L0..G-L5,
s8 frozen result_llc.csv, s11 amendments DA1..DA5).
Run by `PYTHONPATH=python python3 -m pytest tests/unit -q`.  No root, no rig.

The fixture writes result.rpt files in the real single-CHA table format that
breakdown_tor_residency/reduce_v1.parse_rpt reads, and injects a pass table,
so the tests do not depend on which counters the smoke found alive.
"""
import csv
import importlib.util
import pathlib

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
PKG = REPO / "python/experiments/llc_breakdown_counters"


def _load(name):
    spec = importlib.util.spec_from_file_location(name + "_t", PKG / f"{name}.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


red = _load("reduce_llc")
LP = red.LP

TEST_H = (("PASS_T1", "t_wr", (("llc_wr_any", 0x34, 0xFF, 0x1FC2),
                               ("llc_wr_miss", 0x34, 0x01, 0x1FC2),
                               ("llc_wr_m", 0x34, 0x40, 0x1FC2),
                               ("llc_wr_es", 0x34, 0x30, 0x1FC2))),
          ("PASS_T2", "t_vic", (("llc_vic_all", 0x37, 0x0F, 0),)))
DEVICE = "S1.S0_I.CXL_R-owned"
CANARY_OK = {"llc_s": (0.0, 0.0), "llc_m": (0.0, 0.0), "llc_e": (0.0, 0.0),
             "sf_e": (0.0, 0.0)}


@pytest.fixture(autouse=True)
def tables(monkeypatch):
    monkeypatch.setattr(LP, "H_PASSES", TEST_H)
    monkeypatch.setattr(LP, "D_PASSES", (("t_dvic", (("llc_vic_all", 0x37,
                                                     0x0F, 0),)),))


def _line(fig, s0, s1):
    return ("  %-22s 1.0 s1.00[0,1]     S0C1 1.0 s1.00[0,1]    "
            "C15 %.2f s0.10[0.00,1.00] C15 %.2f s0.10[0.00,1.00] 1.0 1.0"
            % (fig, s0, s1))


def _rpt(path, corner, figs, idle="matched"):
    path.parent.mkdir(parents=True, exist_ok=True)
    rows = "\n".join(_line(f, *v) for f, v in figs.items())
    path.write_text(
        "==== cacheline_state_latency ====\ncase: %s\n"
        "tests=16 iters=64 seed=0 pmon_reps=30 pmon_raw=0 pmon_idle=%s "
        "cha_pin=15 sweep=scan\n"
        "  calibrated home CHA index [PA-hash(hammer)]: C15  (home socket S1; "
        "read on BOTH sockets)\n"
        "  cha-bucket: N=16 lines on the home CHA per window\n%s\nDONE\n"
        % (corner, idle, rows))


def _canary(corner):
    c = dict(CANARY_OK)
    if corner in LP.SFE_HOLDER:
        c["sf_e"] = (1.0, 0.0) if LP.SFE_HOLDER[corner] == "s0" else (0.0, 1.0)
    return c


def _run(tmp, new=None, old=None, idle=None, gate_ins=None):
    """A run dir with H (the 8 host corners + one device corner, 2 reps) and
    an old run with the same canaries.  @new[(corner, fig)] = (s0, s1)."""
    new, old, idle, gate_ins = new or {}, old or {}, idle or {}, gate_ins or {}
    run, olddir = tmp / "run", tmp / "old"
    corners = list(LP.HOST_CORNERS) + [DEVICE]
    meta = []
    for corner in corners:
        for rep in (1, 2):
            figs = _canary(corner)
            figs.update({"llc_wr_any": (0.0, 1.0), "llc_wr_miss": (0.0, 0.5),
                         "llc_wr_m": (0.0, 0.5), "llc_wr_es": (0.0, 0.0),
                         "llc_vic_all": (0.0, 0.0)})
            figs.update({f: v for (c, f), v in new.items() if c == corner})
            _rpt(run / "H/raw" / corner / f"r{rep}/result.rpt", corner, figs,
                 idle.get(corner, "matched"))
            ofigs = _canary(corner)
            ofigs.update({f: v for (c, f), v in old.items() if c == corner})
            _rpt(olddir / "raw" / corner / f"r{rep}/result.rpt", corner, ofigs)
            meta.append(dict(corner=corner, rep=rep, bar="b", path=1,
                             requester="S1", opcode="R", holder="h", home="S1",
                             gate_ins_req=gate_ins.get(corner, 1)))
    with open(run / "H/result.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(meta[0]))
        w.writeheader()
        w.writerows(meta)
    return run, olddir


def _rows(run):
    return list(csv.DictReader(open(run / "result_llc.csv", newline="")))


def test_schema_rows_and_clean_run(tmp_path):
    run, old = _run(tmp_path)
    s = red.reduce(run, old)
    assert not s["run_void"] and not s["missing"]
    hdr = (run / "result_llc.csv").read_text().splitlines()[0]
    assert hdr == ",".join(red.SCHEMA)
    rows = _rows(run)
    # 9 corners x 2 reps x (5 slots + 4 canary figures) x 2 sockets
    assert len(rows) == 9 * 2 * 9 * 2
    assert all(r["work"] == r["idle"] == r["net"] == "" for r in rows)   # DA3
    assert {r["gate_canary"] for r in rows if r["corner"] == DEVICE} == {"n/a"}
    assert all(r["quotable"] == "1" for r in rows)


def test_canary_drift_on_a_host_corner_voids_the_run(tmp_path):
    run, old = _run(tmp_path, new={("S1.S0_I.S1_R", "llc_m"): (0.0, 0.5)})
    s = red.reduce(run, old)
    assert s["run_void"]
    assert all(r["quotable"] == "0" for r in _rows(run))


def test_device_corner_drift_is_recorded_not_gated(tmp_path):         # DA1
    run, old = _run(tmp_path, new={(DEVICE, "llc_m"): (5.0, 9.0)})
    assert not red.reduce(run, old)["run_void"]


def test_holder_sf_e_must_be_one(tmp_path):                           # DA2
    bad = {("S1.S1_M.S1_R", "sf_e"): (0.0, 0.5)}
    run, old = _run(tmp_path, new=bad, old=bad)          # no drift, still bad
    assert red.reduce(run, old)["run_void"]


def test_sum_rule_fails_only_its_own_rows(tmp_path):                  # G-L1
    run, old = _run(tmp_path, new={("S1.S0_I.S1_W", "llc_wr_miss"): (0.0, 0.1)})
    red.reduce(run, old)
    rows = _rows(run)
    bad = [r for r in rows if r["corner"] == "S1.S0_I.S1_W" and r["sock"] == "S1"
           and r["figure"].startswith("llc_wr_")]
    assert bad and all(r["gate_sum_rule"] == "fail" and r["quotable"] == "0"
                       for r in bad)
    assert all(r["quotable"] == "1" for r in rows if r["corner"] == "S1.S0_I.S1_R")


def test_an_evicting_cell_is_not_quotable(tmp_path):                  # G-L3
    run, old = _run(tmp_path, new={("S1.S1_M.S1_W", "llc_vic_all"): (0.3, 0.0)})
    red.reduce(run, old)
    rows = [r for r in _rows(run) if r["corner"] == "S1.S1_M.S1_W"
            and r["sock"] == "S0"]
    assert {r["gate_no_evict"] for r in rows if r["figure"] not in
            LP.CANARY_ENC} == {"fail"}
    assert all(r["quotable"] == "0" for r in rows if r["figure"] not in
               LP.CANARY_ENC)


def test_device_cell_needs_matched_idle(tmp_path):                    # G-L4
    run, old = _run(tmp_path, idle={DEVICE: "spin"})
    red.reduce(run, old)
    assert all(r["quotable"] == "0" for r in _rows(run) if r["corner"] == DEVICE)


def test_parent_insert_gate_carries_through(tmp_path):
    run, old = _run(tmp_path, gate_ins={"S0.S0_I.S1_W": 0})
    red.reduce(run, old)
    assert all(r["quotable"] == "0" for r in _rows(run)
               if r["corner"] == "S0.S0_I.S1_W")


def test_hdm_rows_quotable_on_the_ls_socket_only(tmp_path):           # G-L5
    run = tmp_path / "run"
    (run / "D/phaseC").mkdir(parents=True)
    hdr = ("schema_version,run_id,cell_id,case,pool_id,home,bias,op,hint,"
           "write_mode,rsf_history,metric,socket,cha,class,filter,latency_scope,"
           "unit,n_blocks,n_completed,estimate,ci95_lo,ci95_hi,status,"
           "gate_flags,quotable,source_status,raw_source")
    rows = ["1,x,H001,HDM.S0_I.CXL_R-nc,p,HDM,host,RdCurr,0x0,plain,n/a,"
            "cha.llc_vic_all,%s,%s,t_dvic,,,count/op,5,480,0.01,0,0.02,"
            "bounded,ok,1,current_validated,windows.csv:t_dvic" % (s, c)
            for s, c in (("S1", "14"), ("S0", "14"), ("S1", "rest"))]
    (run / "D/phaseC/summary.csv").write_text(hdr + "\n" + "\n".join(rows) + "\n")
    s = red.reduce(run, tmp_path / "none")
    got = [(r["sock"], r["quotable"]) for r in _rows(run)]
    assert sorted(got) == [("S0", "0"), ("S1", "1")]     # "rest" dropped


def test_validate_refuses_what_the_smoke_did_not_find_alive():        # G-L0
    v = [dict(slot="llc_wr_any", group="117", event="0x34", umask="0xff",
              xtra="0x1fc2", verdict="alive"),
         dict(slot="llc_wr_miss", group="117", event="0x34", umask="0x01",
              xtra="0x1fc2", verdict="unexplained"),
         dict(slot="llc_vic_all", group="121", event="0x37", umask="0x0f",
              xtra="0x0", verdict="alive")]
    bad = LP.validate(v)
    assert any("llc_wr_miss" in b for b in bad)          # not alive
    assert any("llc_wr_m " in b or "llc_wr_m is" in b for b in bad)   # absent
    assert not any("llc_vic_all" in b for b in bad)


def test_validate_refuses_an_encoding_drift(monkeypatch):
    monkeypatch.setattr(LP, "H_PASSES", (("PASS_T1", "t_wr", (
        ("llc_wr_any", 0x34, 0xFF, 0x1FE0),)),))
    monkeypatch.setattr(LP, "D_PASSES", ())
    v = [dict(slot="llc_wr_any", group="117", event="0x34", umask="0xff",
              xtra="0x1fc2", verdict="alive")]
    assert LP.validate(v)


def test_validate_refuses_substring_pass_names(monkeypatch):
    monkeypatch.setattr(LP, "H_PASSES", ())
    monkeypatch.setattr(LP, "D_PASSES", (("llc_w", ()), ("llc_wr", ())))
    assert any("substring" in b for b in LP.validate([]))


def test_expectation_table_names_only_real_corners():
    """Every corner ds s7 is transcribed onto exists in the parent matrix
    (breakdown_tor_residency run_v1.CELLS) or the HDM corner naming."""
    exp = _load("expect_llc")
    spec = importlib.util.spec_from_file_location(
        "run_v1_t", REPO / "python/experiments/breakdown_tor_residency/run_v1.py")
    rv1 = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(rv1)
    h_corners = {rv1.corner_of(c) for c in rv1.CELLS}
    for kind, block, corner, fig, sock, want, ref in exp.rows():
        assert kind in ("E", "H") and want in ("0", "1") and sock in ("S0", "S1")
        assert fig in exp.REQ
        if block == "H":
            assert corner in h_corners, corner
        else:
            assert block == "D" and corner.startswith("HDM.") and sock == "S1"


def test_expectation_check_is_strict():
    exp = _load("expect_llc")
    summ = [dict(block="H", corner="S1.S1_M.S1_R", figure="llc_drd_any",
                 sock="S1", net_per_op_median="0.98", quotable_n="3", n="3"),
            dict(block="H", corner="S1.S0_I.S1_R", figure="llc_drd_any",
                 sock="S1", net_per_op_median="0.20", quotable_n="3", n="3")]
    res = {(r["corner"], r["figure"], r["sock"]): r["verdict"]
           for r in exp.check(summ)}
    assert res[("S1.S1_M.S1_R", "llc_drd_any", "S1")] == "hold"
    assert res[("S1.S0_I.S1_R", "llc_drd_any", "S1")] == "outside"
    assert res[("S0.S0_I.S1_R", "llc_drd_any", "S1")] == "missing"
    # every table row is judged: none can be dropped by not being measured
    assert len(exp.check(summ)) == len(exp.rows())


def test_validate_refuses_a_name_that_selects_an_existing_hdm_pass(monkeypatch):
    """pass_selected() is strstr(g_passes, name): `llc_sf` would switch the
    existing `sf` pass on whether or not it was asked for."""
    monkeypatch.setattr(LP, "H_PASSES", ())
    monkeypatch.setattr(LP, "D_PASSES", (("llc_sf", ()),))
    assert any("overlaps the existing HDM pass sf" in b for b in LP.validate([]))
    monkeypatch.setattr(LP, "D_PASSES", (("llc_req", ()),))
    assert not any("overlaps" in b for b in LP.validate([]))
