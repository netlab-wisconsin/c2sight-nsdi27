"""The host self-load THREAD ladder: the run list, the frozen schemas, and the
reducer's arithmetic.

Design spec: doc/specs/2026-09-03-host-selfload-threads-ds.zh.md sections 4, 7.2
and 7.3.

NO HARDWARE, NO ROOT.  Three things are pinned here and nowhere else:

  1. THE PROBE'S CSV WIDTH.  result.csv is one 90-conversion snprintf and the
     header is a concatenation of string literals; adding a column to one and
     not the other yields a file every reader parses happily and that is
     shifted by one column from that point on.  Nothing downstream can see it,
     because the values are all numbers.  The probe checks it at run time too;
     this checks it without hardware.

  2. THE REDUCER'S ARITHMETIC.  The X difference, its pressure scaling, the
     stall fraction read out of a trimmed histogram, and the core_ns fallback
     are exercised against a synthetic run tree.  A reducer that silently
     returns None for a whole column looks exactly like an experiment that
     measured nothing.

  3. THE RUN LIST.  37 runs, one class window per kernel, both own-window
     groups, the home-side groups on P4 only.
"""
import array
import csv
import importlib.util
import json
import os
import subprocess
import sys

import pytest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
RUNNER = os.path.join(REPO, "python", "experiments", "host_bw_lat",
                      "run_selfload_ladder.py")
REDUCER = os.path.join(REPO, "python", "experiments", "host_bw_lat",
                       "reduce_selfload_ladder.py")
PROBE_C = os.path.join(REPO, "src", "experiments", "host_bw_lat",
                       "host_bw_lat_probe.c")


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


@pytest.fixture(scope="module")
def runner():
    return _load(RUNNER, "run_selfload_ladder")


@pytest.fixture(scope="module")
def reducer():
    return _load(REDUCER, "reduce_selfload_ladder")


# ------------------------------------------------------------------ run list

def test_ladder_is_the_ds_thirteen_rungs(runner):
    rungs = [int(x) for x in runner.LADDER.split(",")]
    assert rungs == [0, 1, 2, 3, 4, 6, 8, 10, 12, 16, 20, 24, 31]


def test_phase1_is_thirtyseven_runs(runner):
    n = sum(len(runner.GROUPS[(k, a)])
            for k in runner.KERNELS for a in runner.ARMS)
    assert n == 37


def test_one_class_window_per_kernel(runner):
    """A kernel must be timed in ITS OWN opcode class and never another's."""
    want = {"rd": "tor_drd", "nt": "tor_wcilf", "wb": "tor_clflush"}
    classes = set(want.values())
    for k, g in want.items():
        for arm in runner.ARMS:
            groups = runner.GROUPS[(k, arm)]
            assert g in groups, f"{k}/{arm} is missing {g}"
            other = (classes - {g}) & set(groups)
            assert not other, f"{k}/{arm} carries another kernel's class {other}"


def test_home_side_groups_only_on_p4(runner):
    for k in runner.KERNELS:
        assert "torq_remote" in runner.GROUPS[(k, "s0mem")]
        assert "torq_remote" not in runner.GROUPS[(k, "s1mem")]
        assert "torq_wbq" not in runner.GROUPS[(k, "s1mem")]
    # Only the two WRITE kernels have a home write queue to wait in.
    assert "torq_wbq" in runner.GROUPS[("wb", "s0mem")]
    assert "torq_wbq" in runner.GROUPS[("nt", "s0mem")]
    assert "torq_wbq" not in runner.GROUPS[("rd", "s0mem")]


def test_both_own_window_groups_everywhere(runner):
    """The X difference and the tid filter are two algorithms for one number;
    dropping either leaves it unchecked (ds section 6 item 4)."""
    for k in runner.KERNELS:
        for arm in runner.ARMS:
            assert "tor_own" in runner.GROUPS[(k, arm)]
            assert "irq_own" in runner.GROUPS[(k, arm)]


def test_nt_kernel_maps_to_pressure_dir_wr(runner):
    """The ds calls it `nt`; the probe's flag has said `wr` since 2026-09-02.
    The translation must live in exactly one place."""
    assert runner.PRESS_DIR == {"rd": "rd", "nt": "wr", "wb": "wb"}


def test_probe_argv_never_paces(runner):
    class A:
        reps = 3
        sample_window_s = "2"
        warmup_s = "2"
        samples = "16000"
        chunk_bytes = ""
        ws_per_core = "256M"
        stripe_split = "pool"
        map_in = "/tmp/m.txt"
        probe_cha = "auto"
    av = runner.probe_argv("wb", "s0mem", "tor_clflush", "/tmp/o",
                           runner.LADDER, A)
    assert "--targets" not in av
    assert "--victim-op" not in av
    assert av[av.index("--threads") + 1] == runner.LADDER
    assert av[av.index("--mem-node") + 1] == "0"
    assert av[av.index("--map-in") + 1] == "/tmp/m.txt"
    # Rev 2: the stripe shape is always in the argv, fixed or pool.
    assert av[av.index("--stripe-split") + 1] == "pool"
    A.stripe_split = "fixed"
    av = runner.probe_argv("wb", "s0mem", "tor_clflush", "/tmp/o",
                           runner.LADDER, A)
    assert av[av.index("--stripe-split") + 1] == "fixed"


def test_new_runs_split_the_pool(runner):
    """ds rev 2 (2026-09-04): a bare invocation must run the pool split with
    the 7.75 GiB pool, and must not arm G-press's top-rung half with a number
    measured on rev 1's fixed stripes."""
    d = runner.main_parser().parse_args([])
    assert d.stripe_split == "pool"
    assert d.ws_per_core == "256M"
    assert d.own_groups == "tor_own"
    assert 125.55 not in runner.CEILING.values()
    assert all(v > 0 for v in runner.CEILING.values())


def test_phase0_rev2_is_rd_both_arms_occ(runner):
    """ds section 4.3 rev 2: one new question (does the pool split reach DRAM
    at N = 1?) on both arms, and CEILING for both arms."""
    class A:
        stamp = "S"
    cells = runner.phase0_cells(A)
    assert len(cells) == 2
    assert sorted(arm for _, arm, _, _ in cells) == sorted(runner.ARMS)
    assert all(k == "rd" and g == "occ" for k, _, g, _ in cells)
    assert [int(x) for x in runner.PHASE0_LADDER.split(",")] == [0, 1, 4, 31]
    assert all(out.endswith("_p0_occ") for _, _, _, out in cells)


def test_run_dirs_are_unique_and_mark_phase0(runner):
    class A:
        stamp = "S"
        arms = "s1mem,s0mem"
        kernels = "rd,nt,wb"
        own_groups = "both"
    cells = runner.phase1_cells(A)
    assert len({c[3] for c in cells}) == len(cells)
    assert runner.run_dir("rd", "s1mem", "S", "occ", True).endswith("_p0_occ")
    assert runner.run_dir("rd", "s1mem", "S", "occ", False).endswith("_S_occ")


def test_rig_lock_is_opened_in_append_mode():
    """ds section 9 danger 1.  The lock file carries a hand-written history of
    who held the rig; a "w" open destroys it."""
    src = open(RUNNER).read()
    assert 'open(RIGLOCK, "a")' in src
    assert 'open(RIGLOCK, "w")' not in src


def test_selftest_exits_clean():
    rc = subprocess.call([sys.executable, RUNNER, "--selftest"])
    assert rc == 0


# ------------------------------------------------- the probe's frozen schema

def _probe_header():
    """The HBL_CSV_HEADER literal, reassembled from the C source.

    Block comments come out FIRST: the macro carries several, they span lines
    without the backslash the splicer needs, and one of them quotes a phrase
    that would otherwise be read as a column name.  (GCC accepts this shape --
    the built binary emits the full 127-column header -- but a naive reader of
    the source does not.)"""
    import re as _re0
    src = _re0.sub(r"/\*.*?\*/", " ", open(PROBE_C).read(), flags=_re0.S)
    lines = src.splitlines()
    i = next(k for k, ln in enumerate(lines)
             if ln.startswith("#define HBL_CSV_HEADER"))
    body = []
    while i < len(lines):
        body.append(lines[i])
        if not lines[i].rstrip().endswith("\\"):
            break
        i += 1
    import re as _re
    out = []
    for ln in body:
        out += _re.findall(r'"([^"]*)"', ln)
    return "".join(out)


def test_probe_csv_schema_is_nine_and_appended():
    hdr = _probe_header().split(",")
    # schema 8's first and last columns must not have moved.
    assert hdr[0] == "schema_version"
    assert hdr[1] == "run_id"
    i = hdr.index("press_seed_lines")          # schema 8's last column
    assert hdr[i + 1] == "ladder_mode", "schema 9 must APPEND, not insert"
    # schema 9's block is CONTIGUOUS and ends where it always did.  It is no
    # longer the tail of the header -- schema 10 (the queue-chain census,
    # ds 2026-09-04) appended after it -- so the freeze is stated as "own_s3
    # is followed by schema 10's first column", which is what "append only"
    # actually means.  tests/unit/test_hbl_schema10.py owns the rest.
    j = hdr.index("own_s3")
    assert hdr[j - 3:j + 1] == ["own_s0", "own_s1", "own_s2", "own_s3"]
    assert hdr[j + 1] == "m2m_set", "schema 10 must APPEND, not insert"
    # Every column the ds section 7.2 table names.
    for c in ["ladder_mode", "press_threads_active", "press_cpus_active",
              "probe_op", "probe_fence", "probe_frame_ns", "probe_lines",
              "probe_gib_s", "achieved_total_gib_s", "lat_p25_ns",
              "lat_p75_ns", "hist_samples", "raw_decimate_k", "probe_cha",
              "probe_cha_home", "family_m", "family_lines", "po_press_lines",
              "x_s0_co", "x_s3_po", "ctl_mean_s0_co", "ctl_sd_s3_co",
              "ctl_mean_s0_po", "xh_s0_co", "xh_s3_po", "ctlh_mean_s3_co"]:
        assert c in hdr, c
    assert len(hdr) == len(set(hdr)), "a column name is repeated"


def test_probe_writes_the_current_schema_version():
    # Bumped 9 -> 10 on 2026-09-04 (append-only; see test_hbl_schema10.py) and
    # 10 -> 11 on 2026-09-05 (rsf_bwlat, append-only; test_rsf_bwlat.py pins
    # the appended block).  The -2.0 sentinel is the part this test really
    # pins: it is how a reader tells a threads row from an unpaced target row
    # without the manifest.
    # ... and 11 -> 12 on 2026-09-05 (ntw_nail, append-only; test_ntw_nail.py).
    src = open(PROBE_C).read()
    assert "12, e->run_id, rep," in src
    assert 'threads_mode ? -2.0 : (unpaced ? -1.0 : target)' in src


# ------------------------------------------------------------ reducer maths

def test_scale_is_the_delivered_line_ratio(reducer):
    r = {"po_press_lines": "1000", "pressure_completed_bytes": str(1100 * 64)}
    assert reducer.scale(r) == pytest.approx(1.1)
    # The parked rung has no pressure at all: the press_only window measured
    # the ambient, so nothing is subtracted.
    assert reducer.scale({"po_press_lines": "0",
                          "pressure_completed_bytes": "0"}) == 0.0


def test_xdiff_removes_the_pressures_share(reducer):
    """co has probe + pressure on X; po has pressure only.  With s = 1 the
    difference must return the probe's own residency exactly."""
    r = {"x_s0_co": "3000", "x_s0_po": "2000",     # occupancy ticks
         "x_s1_co": "110", "x_s1_po": "100",       # inserts
         "po_press_lines": "1000",
         "pressure_completed_bytes": str(1000 * 64)}
    assert reducer.xdiff(r, "x", "s0", "s1") == pytest.approx(100.0)
    assert reducer.xdiff_ins(r) == pytest.approx(10.0)


def test_xdiff_refuses_a_non_positive_denominator(reducer):
    r = {"x_s0_co": "10", "x_s0_po": "10", "x_s1_co": "5", "x_s1_po": "5",
         "po_press_lines": "1", "pressure_completed_bytes": "64"}
    assert reducer.xdiff(r, "x", "s0", "s1") is None


def test_xdiff_is_none_when_a_column_is_empty(reducer):
    r = {"x_s0_co": "", "x_s0_po": "1", "x_s1_co": "1", "x_s1_po": "1"}
    assert reducer.xdiff(r, "x", "s0", "s1") is None


def test_hist_stall_counts_the_overflow_bin(reducer):
    counts = array.array("I", [0] * 500)
    counts[100] = 900          # fast samples
    counts[400] = 90           # slow samples
    over = 10                  # >= 262144 ns, always a stall
    frac = reducer.hist_stall(counts, over, 300.0)
    assert frac == pytest.approx((90 + 10) / 1000.0)
    # A threshold past the last bin still counts the overflow.
    assert reducer.hist_stall(counts, over, 9e9) == pytest.approx(0.01)


def test_div_is_null_safe(reducer):
    assert reducer.div(None, 1) is None
    assert reducer.div(1, 0) is None
    assert reducer.div(1, None) is None
    assert reducer.div(4, 2) == 2.0


# ------------------------------------------------------- end-to-end reduce

HDR = ["schema_version", "rep", "valid", "ladder_mode",
       "press_threads_active", "achieved_total_gib_s", "achieved_bw_gib_s",
       "probe_gib_s", "lat_p25_ns", "lat_p50_ns", "lat_p75_ns", "lat_p95_ns",
       "probe_frame_ns", "delta_p50_ns", "pressure_completed_bytes",
       "probe_lines", "hist_samples", "tor_inserts", "tor_occupancy",
       "cha_ev2", "tor_inserts_home", "tor_occupancy_home",
       "own_s0", "own_s1", "po_press_lines",
       "x_s0_co", "x_s0_po", "x_s1_co", "x_s1_po",
       "xh_s0_co", "xh_s0_po", "xh_s1_co", "xh_s1_po",
       "rpq_occupancy", "rpq_inserts", "wpq_occupancy", "wpq_inserts",
       "imc_cas_rd", "imc_cas_wr", "m2m_dir_lookup", "m2m_dir_update"]


def _row(n, rep, **kw):
    r = {k: "" for k in HDR}
    r.update({"schema_version": "9", "rep": str(rep), "valid": "1",
              "ladder_mode": "threads", "press_threads_active": str(n),
              "achieved_total_gib_s": "%.4f" % (10.0 * n + 1.0),
              "achieved_bw_gib_s": "%.4f" % (10.0 * n),
              "probe_gib_s": "1.0",
              "lat_p25_ns": "90", "lat_p50_ns": "%d" % (100 + 10 * n),
              "lat_p75_ns": "120", "lat_p95_ns": "200",
              "probe_frame_ns": "20", "delta_p50_ns": "%d" % (10 * n),
              "pressure_completed_bytes": str(1000 * n * 64),
              "probe_lines": "1000", "hist_samples": "1000",
              "tor_inserts": "1000", "tor_occupancy": "230000",
              "po_press_lines": str(1000 * n) if n else "0",
              "x_s0_co": "230000", "x_s0_po": "0",
              "x_s1_co": "1000", "x_s1_po": "0"})
    r.update(kw)
    return r


def _write_run(root, kernel, arm, stamp, group, rows, man=None):
    d = os.path.join(root, "log", "host_bw_lat",
                     f"selfload_{kernel}_{arm}_{stamp}_{group}")
    os.makedirs(os.path.join(d, "raw_datadir"), exist_ok=True)
    with open(os.path.join(d, "result.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=HDR)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    with open(os.path.join(d, "manifest.json"), "w") as fh:
        json.dump(man or {"probe_cha": 9, "probe_cha_home": 9,
                          "family_m": 19}, fh)
    return d


def _write_hist(d, stem, counts, over):
    """One trimmed histogram plus its index line, exactly as the probe writes
    them: bins 0..n-2 are nanoseconds, the LAST value is the overflow."""
    a = array.array("I", list(counts) + [over])
    with open(os.path.join(d, "raw_datadir", f"{stem}.co_run.hist.u32"),
              "wb") as fh:
        a.tofile(fh)
    with open(os.path.join(d, "raw_datadir", "index.txt"), "a") as fh:
        fh.write(f"V seq=0 name={stem}.co_run.hist n={len(a)} width=4 "
                 f"min=0 max=1 label=fmt=hist1ns_trimmed_last_is_overflow\n")


def test_reduce_end_to_end(tmp_path, reducer):
    root = str(tmp_path)
    stamp = "T"
    for kernel in ["rd"]:
        occ = _write_run(root, kernel, "s1mem", stamp, "occ",
                         [_row(0, 1), _row(4, 1)])
        # The parked rung's p50 is 100 ns, so the stall threshold is 300 ns.
        for n, stem in ((0, "c1.n0.rep1"), (4, "c2.n4.rep1")):
            counts = [0] * 500
            counts[100] = 950
            counts[400] = 50
            _write_hist(occ, stem, counts, 0)
        _write_run(root, kernel, "s1mem", stamp, "tor_own",
                   [_row(0, 1, own_s0="230000", own_s1="1000"),
                    _row(4, 1, own_s0="460000", own_s1="1000")])
        _write_run(root, kernel, "s1mem", stamp, "irq_own",
                   [_row(0, 1, own_s0="23000", own_s1="1000"),
                    _row(4, 1, own_s0="23000", own_s1="1000")])
        # THE CLASS RUN is where x_res and x_ins_frac come from: the probe's
        # own timed opcode, one per sample.  The `occ` run above carries the
        # AGGREGATE, which for rd also holds the core's clean L2 eviction and
        # is therefore a load-dependent blend -- x_res_ia, not x_res.
        _write_run(root, kernel, "s1mem", stamp, "tor_drd",
                   [_row(0, 1, x_s0_co="184000", x_s1_co="1000"),
                    _row(4, 1, x_s0_co="184000", x_s1_co="1000")])
    rows, path, _ = reducer.reduce_arm(root, "s1mem", stamp, False,
                                       os.path.join(root, "out"))
    assert os.path.exists(path)
    by_n = {r["threads"]: r for r in rows}
    assert set(by_n) == {0, 4}

    # x_res comes from the CLASS run: 184000 ticks / 1000 / 2.3 GHz = 80 ns.
    assert by_n[0]["x_res"] == pytest.approx(80.0)
    assert by_n[0]["x_ins_frac"] == pytest.approx(1.0)
    # ... and the aggregate stays in its own column: 230000/1000/2.3 = 100 ns.
    assert by_n[0]["x_res_ia"] == pytest.approx(100.0)
    assert by_n[0]["x_ins_ia_frac"] == pytest.approx(1.0)
    # own_res from the tid group; own_ing_res from irq_own.
    assert by_n[0]["own_res"] == pytest.approx(100.0)
    assert by_n[0]["own_ing_res"] == pytest.approx(10.0)
    # core_ns = p50 - the INGRESS X difference - the CLASS X difference.  It is
    # never built from the tid pair: on this part FILTER0.tid gates
    # TOR_INSERTS and not TOR_OCCUPANCY (measured 0.00044 vs 0.38 of the socket
    # at 31 threads), so the tid groups can count the probe's requests but
    # cannot time them.  This synthetic run has no `ingress` group, so there is
    # no ingress difference and core_ns is absent -- which is the right answer,
    # not a zero.
    assert by_n[0]["core_ns"] is None
    assert by_n[0]["core_src"] == "missing"
    # The tid count IS valid and is still reported.
    assert by_n[0]["own_ins_frac"] == pytest.approx(1.0)
    assert by_n[4]["own_res"] == pytest.approx(200.0)
    # 50 of 1000 samples are at 400 ns, past 3 x 100 ns.
    assert by_n[0]["stall_frac"] == pytest.approx(0.05)
    assert by_n[4]["ach_total_gib_s"] == pytest.approx(41.0)
    assert by_n[4]["ncells"] == 1 and by_n[4]["nvalid"] == 1


def test_reduce_falls_back_to_the_x_difference(tmp_path, reducer):
    """With no tid run the reducer must still produce core_ns -- from the X
    difference -- and SAY so, because the two are not the same measurement."""
    root = str(tmp_path)
    _write_run(root, "rd", "s1mem", "T", "occ", [_row(0, 1)])
    _write_run(root, "rd", "s1mem", "T", "ingress", [_row(0, 1)])
    _write_run(root, "rd", "s1mem", "T", "tor_drd",
               [_row(0, 1, x_s0_co="184000", x_s1_co="1000")])
    rows, _, _ = reducer.reduce_arm(root, "s1mem", "T", False,
                                    os.path.join(root, "out"))
    r = rows[0]
    # p50 - the ingress X difference - the CLASS X difference = 100 - 100 - 80,
    # which is NEGATIVE: a failed subtraction, reported as such rather than as
    # a number.
    assert r["core_src"] == "unclosed"
    assert r["core_ns"] is None


def test_reduce_skips_invalid_cells_but_counts_them(tmp_path, reducer):
    root = str(tmp_path)
    bad = _row(0, 1)
    bad["valid"] = "0"
    bad["lat_p50_ns"] = "9999"
    _write_run(root, "rd", "s1mem", "T", "occ", [bad, _row(0, 2)])
    rows, _, _ = reducer.reduce_arm(root, "s1mem", "T", False,
                                    os.path.join(root, "out"))
    r = rows[0]
    assert r["ncells"] == 2 and r["nvalid"] == 1
    assert r["p50"] == pytest.approx(100.0)


def test_reduce_ignores_target_mode_rows(tmp_path, reducer):
    """A `--targets` run in the same directory family must contribute nothing:
    its x axis is a commanded bandwidth, not a thread count."""
    root = str(tmp_path)
    tgt = _row(0, 1)
    tgt["ladder_mode"] = "target"
    _write_run(root, "rd", "s1mem", "T", "occ", [tgt])
    rows, _, _ = reducer.reduce_arm(root, "s1mem", "T", False,
                                    os.path.join(root, "out"))
    assert rows == []


def test_summary_schema_is_frozen(reducer, tmp_path):
    root = str(tmp_path)
    _write_run(root, "rd", "s1mem", "T", "occ", [_row(0, 1)])
    _, path, _ = reducer.reduce_arm(root, "s1mem", "T", False,
                                    os.path.join(root, "out"))
    hdr = next(csv.reader(open(path)))
    assert hdr == reducer.COLS
    # Every name the ds section 7.3 block lists.
    for c in ["kernel", "arm", "threads", "ach_total_gib_s", "ach_press_gib_s",
              "probe_gib_s", "p25", "p50", "p75", "p95", "stall_frac",
              "frame_ns", "delta", "ia_res", "ing_res", "rej_per_ins",
              "class_res", "class_ins_op", "x_res", "x_ins_frac", "x_ing_res",
              "own_res", "own_ins_frac", "own_ing_res", "core_ns", "rrq_res",
              "x_res_ia", "x_ins_ia_frac",
              "wbq_res", "wbq_ins_op", "rrq_ins_op", "xh_rrq_res",
              "xh_wbq_res", "rpq_res_ns", "wpq_res_ns", "cas_rd_op",
              "cas_wr_op", "dir_lk_op", "dir_up_op", "ncells", "nvalid"]:
        assert c in hdr, c
