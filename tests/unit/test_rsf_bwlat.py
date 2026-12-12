"""rsf_bwlat: the probe's schema-11 columns, the runner's run list and argv
shape, and the reducer's arithmetic.

Design spec: doc/specs/2026-09-05-rsf-bwlat-ds.zh.md sections 3, 4, 7.
Execution sheet: doc/specs/2026-09-05-rsf-bwlat-plan.zh.md.

NO HARDWARE, NO ROOT.  The CSV width is pinned here the way
test_selfload_ladder.py pins schema 10: the header is one concatenation of
string literals and the row is four snprintf buffers, and a column added to
one and not the other shifts every later column silently.
"""
import importlib.util
import os

import pytest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
PROBE_C = os.path.join(REPO, "src", "experiments", "host_bw_lat",
                       "host_bw_lat_probe.c")


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


@pytest.fixture(scope="module")
def selfload_test():
    """The schema-10 test module, for its HBL_CSV_HEADER reassembler."""
    return _load(os.path.join(os.path.dirname(__file__),
                              "test_selfload_ladder.py"), "test_selfload_ladder")


# ------------------------------------------------------------------ schema 11

RSF_TAIL = ["mem_kind", "home_socket", "press_node", "probe_node",
            "probe_kind", "cha_rel", "cha_y", "pool_windows",
            "pool_cha_bytes", "pool_lines",
            "t_rfo_mean_ns", "t_rfo_p25_ns", "t_rfo_p50_ns", "t_rfo_p75_ns",
            "t_wb_mean_ns", "t_wb_p25_ns", "t_wb_p50_ns", "t_wb_p75_ns",
            "sock0_s0", "sock0_s1", "sock0_s2", "sock0_s3",
            "sock1_s0", "sock1_s1", "sock1_s2", "sock1_s3"]


def test_schema11_header_appends_the_rsf_columns(selfload_test):
    cols = selfload_test._probe_header().split(",")
    # schema 10's last column is where the rsf block starts (append-only).
    assert "burst_count" in cols
    tail = cols[cols.index("burst_count") + 1:]
    # The rsf block is intact and in place; what follows it is schema 12's
    # ntw_nail block (append-only), pinned by tests/unit/test_ntw_nail.py.
    assert tail[:len(RSF_TAIL)] == RSF_TAIL
    assert tail[len(RSF_TAIL):][:1] == ["peer_cpu"]


def test_schema11_row_version_and_four_buffers():
    src = open(PROBE_C).read()
    # 11 -> 12 the same day (ntw_nail, append-only): the rsf block is
    # unchanged, the version number moved with the columns after it.
    assert "12, e->run_id, rep," in src, "the row must write schema 12 (11 + ntw_nail)"
    assert '"%s%s%s%s", row, row2, row3, row4' in src, \
        "the row is emitted as FOUR spliced buffers"
    assert 'snprintf(joined, sizeof(joined), "%s%s%s%s", row, row2, row3, row4)' in src, \
        "the run-time width check must join the same four buffers"


def test_socket_blocks_are_four_fields_on_both_branches():
    """sk[0] / sk[1] are spliced in at one %s each: the populated branch writes
    four values, the empty branch must write exactly three commas."""
    import re
    src = re.sub(r"/\*.*?\*/", " ", open(PROBE_C).read(), flags=re.S)
    m = re.search(r'else snprintf\(sk\[sock\], sizeof sk\[sock\], "([,]*)"\);', src)
    assert m, "the empty branch of sk moved"
    assert m.group(1) == ",,,"
    assert '"%llu,%llu,%llu,%llu"' in src


# ------------------------------------------------------------------ runner

RUNNER = os.path.join(REPO, "python", "experiments", "rsf_bwlat", "run_rsf_bwlat.py")
REDUCER = os.path.join(REPO, "python", "experiments", "rsf_bwlat", "reduce_rsf_bwlat.py")


@pytest.fixture(scope="module")
def runner():
    return _load(RUNNER, "run_rsf_bwlat")


@pytest.fixture(scope="module")
def reducer():
    return _load(REDUCER, "reduce_rsf_bwlat")


class _Args:
    reps = 3
    sample_window_s = "2"
    warmup_s = "2"
    samples = "16000"
    map_in = "/tmp/map.txt"
    probe_cha = "auto"
    stamp = "S"
    short_ladder = "0,2,8,31"
    pool_windows = 8
    hdm_node = 2
    threads = "0,1,2,3,4,5,6,8,10,12,16,24,31"
    lines = []
    groups = []


def _sysfs_ok():
    return os.path.exists("/sys/devices/system/node/node1/cpulist")


def test_eight_lines_two_figures(runner):
    cells = runner.phase1_cells(_Args())
    lines = {(c.pressure, c.probe, c.arm) for c in cells}
    assert len(lines) == 12   # three pressures x two probes x two arms (ds rev 4)
    groups = {(c.pressure, c.probe, c.arm, c.group) for c in cells}
    assert len(groups) == 4 * len(runner.PRESSURES) * (len(runner.FULL_GROUPS) + len(runner.SHORT_GROUPS))
    # the thin groups run the short ladder, the full groups the whole one;
    # tor_drd is the read pressure's HDM reach witness and runs the whole
    # ladder under rd_ls pressure
    for c in cells:
        if c.group in runner.SHORT_GROUPS and not (
                c.group in runner.FULL_UNDER_RD and c.pressure == "rd_ls"):
            assert c.threads == "0,2,8,31"
        else:
            assert c.threads == _Args.threads
    assert len({c.out for c in cells}) == len(cells)


def test_sockets_follow_the_kind(runner):
    a = _Args()
    av2 = runner.probe_argv("wr_rs", "wr_rs", "diff", "hdm", "occ", "/tmp/o",
                            a.threads, a)
    assert av2[av2.index("--host-node") + 1] == "0"
    assert av2[av2.index("--host-socket") + 1] == "0"
    assert av2[av2.index("--press-node") + 1] == "0"
    assert "--interf-group" not in av2                 # same socket: no park pool
    assert av2[av2.index("--pressure-dir") + 1] == "wb"
    assert av2[av2.index("--probe-kind") + 1] == "wr_rs"
    assert av2[av2.index("--pool-cha") + 1] == "diff"
    assert av2[av2.index("--mem-kind") + 1] == "hdm"
    assert av2[av2.index("--mem-node") + 1] == "2"
    assert av2[av2.index("--stripe-split") + 1] == "pool"
    assert av2[av2.index("--ws-per-core") + 1] == "256K"
    assert av2[av2.index("--press-set") + 1] == "none"
    assert "--targets" not in av2 and "--victim-op" not in av2
    av3 = runner.probe_argv("rd_ls", "rd_ls", "same", "hdm", "occ", "/tmp/o",
                            a.threads, a)
    assert av3[av3.index("--press-set") + 1] == "levels"
    assert av3[av3.index("--host-node") + 1] == "1"
    if _sysfs_ok():
        av = runner.probe_argv("rd_ls", "wr_rs", "same", "hdm", "occ", "/tmp/o",
                               a.threads, a)
        assert av[av.index("--host-node") + 1] == "0"      # RS write probe
        assert av[av.index("--press-node") + 1] == "1"     # LS read pressure
        assert av[av.index("--pressure-dir") + 1] == "rd"
        assert av[av.index("--interf-group") + 1] == "parked"
        assert av[av.index("--interf-threads") + 1] == "31"
        cpus = av[av.index("--interf-cpus") + 1].split(",")
        assert len(cpus) == 31 and "0" not in cpus         # the probe core is out


def test_spread_and_twin(runner):
    a = _Args()
    av = runner.probe_argv("rd_ls", "rd_ls", "spread", "hdm", "occ", "/tmp/o", "31", a)
    assert av[av.index("--pool-cha") + 1] == "spread"
    assert av[av.index("--ws-per-core") + 1] == "128M"
    av = runner.probe_argv("rd_ls", "rd_ls", "same", "dram", "occ", "/tmp/o", "0,2,8,31", a)
    assert av[av.index("--mem-kind") + 1] == "dram"
    assert av[av.index("--mem-node") + 1] == "1"


def test_phase0_and_phase2_lists(runner):
    a = _Args()
    p0 = runner.phase0_cells(a)
    kinds = {(c.pressure, c.probe, c.arm, c.mem_kind, c.group, c.threads) for c in p0}
    assert ("rd_ls", "rd_ls", "same", "hdm", "tor_cxl_ia", "31") in kinds
    assert ("rd_ls", "rd_ls", "spread", "dram", "tor_cxl_ia", "31") in kinds
    assert ("wr_rs", "wr_rs", "same", "hdm", "torq_remote", runner.PHASE0_LADDER) in kinds
    assert sum(1 for c in p0 if c.arm == "spread" and c.mem_kind == "hdm") == 3
    p2 = runner.phase2_cells(a)
    assert len(p2) == 36 and all(c.mem_kind == "dram" and c.threads == "0,2,8,31"
                                 for c in p2)


def test_run_dir_naming(runner):
    d = runner.run_dir("wr_rs", "rd_ls", "diff", "hdm", "S", "occ", "p1")
    assert d.endswith("wr_rs_rd_ls_diff_hdm_S_occ")
    assert runner.run_dir("rd_ls", "rd_ls", "same", "hdm", "S", "occ", "p0") \
        .endswith("rd_ls_rd_ls_same_hdm_S_p0_occ")
    assert runner.run_dir("rd_ls", "rd_ls", "same", "dram", "S", "occ", "p2") \
        .endswith("rd_ls_rd_ls_same_dram_S_occ")


# ------------------------------------------------------------------ reducer

def _row(**kw):
    """A schema-11 row with everything the reducer reads, defaulted."""
    base = dict(ladder_mode="threads", pressure_dir="rd", probe_kind="wr_rs",
                cha_rel="same", mem_kind="hdm", press_threads_active="4",
                rep="1", valid="1", notes="", achieved_total_gib_s="10.0",
                achieved_bw_gib_s="9.9", probe_gib_s="0.1",
                lat_p25_ns="500", lat_p50_ns="600", lat_p75_ns="700",
                lat_p95_ns="900", lat_mean_ns="620", probe_frame_ns="30",
                t_rfo_mean_ns="400", t_rfo_p25_ns="380", t_rfo_p50_ns="395",
                t_rfo_p75_ns="420", t_wb_mean_ns="220", t_wb_p25_ns="200",
                t_wb_p50_ns="215", t_wb_p75_ns="240",
                pressure_completed_bytes=str(1000 * 64), probe_lines="100",
                press_seed_lines="0", po_press_lines="1000",
                tor_inserts="", tor_occupancy="", tor_inserts_home="",
                tor_occupancy_home="", cha_ev2="", cha_ev3="", cha_ev2_home="",
                cha_ev3_home="", hist_samples="100", press_set="none",
                press_c3="", imc_cas_rd="", imc_cas_wr="", m2m_dir_lookup="",
                x_s0_co="", x_s1_co="", x_s0_po="", x_s1_po="",
                xh_s0_co="", xh_s1_co="", xh_s0_po="", xh_s1_po="")
    for s in range(2):
        for q in range(4):
            base[f"sock{s}_s{q}"] = ""
    base.update(kw)
    return base


def _write_run(root, name, rows):
    d = os.path.join(root, "log", "rsf_bwlat", name)
    os.makedirs(os.path.join(d, "raw_datadir"), exist_ok=True)
    import csv
    with open(os.path.join(d, "result.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
        w.writeheader()
        for r in rows:
            w.writerow(r)
    import json
    with open(os.path.join(d, "manifest.json"), "w") as fh:
        json.dump({"probe_cha": 5, "probe_cha_home": 13, "cha_y": -1,
                   "pool_windows": 8, "pool_m": 19}, fh)
    return d


def test_reducer_joins_groups_and_takes_the_class_from_the_right_socket(tmp_path, reducer):
    root = str(tmp_path)
    # the RS write probe under the LS read pressure, same arm, HDM: N=0 and N=4
    occ = [_row(press_threads_active="0", achieved_total_gib_s="0.3",
                lat_mean_ns="500", t_rfo_mean_ns="300", t_wb_mean_ns="200",
                press_set="levels", press_c3="", imc_cas_rd="1", imc_cas_wr="0"),
           _row(press_set="levels", press_c3="1005", imc_cas_rd="2", imc_cas_wr="1",
                x_s0_co="230000", x_s1_co="1100", x_s0_po="23000", x_s1_po="100")]
    torq = [_row(press_threads_active="0", tor_occupancy_home="23000",
                 tor_inserts_home="100", cha_ev3_home="100",
                 xh_s0_co="23000", xh_s1_co="100", xh_s0_po="0", xh_s1_po="0",
                 sock0_s2="3"),
            _row(tor_occupancy_home="253000", tor_inserts_home="1100",
                 cha_ev3_home="1100",
                 xh_s0_co="253000", xh_s1_co="1100", xh_s0_po="230000", xh_s1_po="1000",
                 sock0_s2="40")]
    ipq = [_row(sock0_s0="2300", sock0_s1="50", sock1_s3="7")]
    _write_run(root, "rd_ls_wr_rs_same_hdm_S_occ", occ)
    _write_run(root, "rd_ls_wr_rs_same_hdm_S_torq_remote", torq)
    _write_run(root, "rd_ls_wr_rs_same_hdm_S_rs_ipq", ipq)
    rows, gaps, path = reducer.reduce_all(root, "S", "p1", os.path.join(root, "out"))
    by_n = {r["threads"]: r for r in rows}
    assert set(by_n) == {0, 4}
    r4 = by_n[4]
    assert r4["pressure_kind"] == "rd_ls" and r4["probe_kind"] == "wr_rs"
    assert r4["witness_shared"] == 0            # read pressure, write probe
    # the write probe's class is the HOME RRQ window: 253000/1100 ticks / 2.3
    assert r4["class_res"] == pytest.approx(253000 / 1100 / 2.3)
    # x_res for the write probe comes from the xh_* (home) block, scaled by
    # s = delivered/po = 1000/1000 = 1: (253000-230000)/(1100-1000)/2.3
    assert r4["x_res"] == pytest.approx((253000 - 230000) / (1100 - 1000) / 2.3)
    # ipq_per_op: torq_remote's sock0 slot 2 / press lines = 40/1000, and the
    # rs_ipq run's sock0 slot 1 / press lines = 50/1000 -> median of the two
    assert r4["ipq_per_op"] == pytest.approx(0.045)
    assert r4["rs_ipq_res_ns"] == pytest.approx(2300 / 50 / 2.3)
    assert r4["snoops_sent_op"] == pytest.approx(7 / 1100)
    # the pressure's own reach: press_c3 / press lines
    assert r4["press_l3_miss_op"] == pytest.approx(1.005)
    # the two halves and the sum
    assert r4["t_rfo_mean"] == pytest.approx(400) and r4["t_wb_mean"] == pytest.approx(220)
    assert r4["mean"] == pytest.approx(620)
    # leak: cas per op = (2+1)/1100
    assert r4["cas_rd_op"] == pytest.approx(2 / 1100)
    assert r4["ncells"] == 1 and r4["nvalid"] == 1
    assert r4["probe_cha"] == 5 and r4["probe_cha_home"] == 13
    # gaps: only the same arm exists -> empty gap columns, not zeros
    assert gaps and gaps[0]["gap_hdm"] is None
    assert os.path.exists(path)


def test_reducer_gap_table(reducer):
    rows = [{"pressure_kind": "rd_ls", "probe_kind": "rd_ls", "cha_rel": a,
             "mem_kind": m, "threads": 4, "mean": v}
            for a, m, v in (("same", "hdm", 700.0), ("diff", "hdm", 650.0),
                            ("same", "dram", 130.0), ("diff", "dram", 120.0))]
    g = reducer.gap_table(rows)
    assert len(g) == 1
    assert g[0]["gap_hdm"] == pytest.approx(50.0)
    assert g[0]["gap_dram"] == pytest.approx(10.0)
    assert g[0]["gap_hdm_minus_dram"] == pytest.approx(40.0)


def test_reducer_ignores_non_rsf_rows(reducer):
    assert reducer.line_key({"ladder_mode": "threads", "pressure_dir": "rd",
                             "probe_kind": "follow"}) is None
    assert reducer.line_key({"ladder_mode": "target", "pressure_dir": "rd",
                             "probe_kind": "rd_ls"}) is None
    assert reducer.line_key({"ladder_mode": "threads", "pressure_dir": "wb",
                             "probe_kind": "rd_ls", "cha_rel": "diff",
                             "mem_kind": "hdm"}) == ("wr_rs", "rd_ls", "diff", "hdm")
