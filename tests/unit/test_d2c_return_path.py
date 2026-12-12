"""d2c_return_path: reducer + driver tests, synthetic data only.

Design: doc/specs/2026-09-04-d2c-return-path-ds.zh.md (§5 gates, §6 shapes,
§7 the frozen schema, §8 "what may go in tests/unit").
Run by `make check` via `PYTHONPATH=python python3 -m pytest tests/unit -q`.
No root, no rig, no MSR, no perf, no matplotlib.
"""
import csv, importlib.util, json, pathlib, textwrap

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
PKG = REPO / "python/experiments/d2c_return_path"


def _load(name):
    spec = importlib.util.spec_from_file_location(name, PKG / f"{name}.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


red = _load("reduce_d2c")
cells = _load("d2c_cells")
run = _load("run_d2c_return_path")


# ── fixtures ────────────────────────────────────────────────────────────────
def rpt_text(case, home_sock, median, hot, snp, nosnp, lnd, occ, ins, cls_occ, cls_ins,
             idle="matched"):
    """A result.rpt whose single-CHA table carries exactly the figures the
    reducer reads.  The calib column layout is the one reduce_v1.CAL matches:
        <fig> <sum> s<sd>[lo,hi]  S<x>C<y> <top1> s<sd>[lo,hi]  C<i> <v> s<sd>[lo,hi]  C<i> <v> s<sd>[lo,hi]  <r1> <r2>
    """
    def row(name, s0, s1):
        return (f"  {name:<22s} 99.0 s1.00[0,0]        S1C15 9.0 s1.00[0,0]      "
                f"C15 {s0:.2f} s0.00[0.00,0.00] C15 {s1:.2f} s0.00[0.00,0.00] 1.00        1.00")
    body = [
        "==== cacheline_state_latency ====",
        f"case: {case}",
        "home=S1(node1) start=I@S0(cpu2) op=R@S1(cpu36)",
        f"tests=16 iters=64 seed=0 pmon_reps=30 pmon_raw=0 pmon_raw_effective=0 "
        f"pmon_idle={idle} cha_pin=15 tsc_per_ns=2.0000 sweep=scan",
        f"timed: samples=1024 median_ns={median} min_ns=1 max_ns=2",
    ]
    if hot is not None:
        body.append(f"timed_hot_floor: samples=1024 median_ns={hot} min_ns=20 max_ns=24")
    body += [
        "",
        "==== single-CHA noise check ====",
        f"  calibrated home CHA index [PA-hash(hammer)]: C15  (home socket S{home_sock}; read on BOTH sockets)",
        "  cha-bucket: N=16 lines on the home CHA per window",
        "  figure                 sum_all_CHA(both)          top1_CHA(per-rep max)        calib_S0(idx)            calib_S1(idx)            ratio_top1  ratio_calib",
        row("dir_lookup_snp", 0.0, snp),
        row("dir_lookup_nosnp", 0.0, nosnp),
        row("osb_bcst", 0.0, 1.0),
        row("snoops_sent_all", 0.0, 1.0),
        row("snoop_resp_lnd", 0.0, lnd),
        row(cls_occ, 0.0, occ),
        row(cls_ins, 0.0, ins),
        "DONE",
    ]
    return "\n".join(body) + "\n"


LAT_CSV = ("test,line,pa,cpu,latency_ns,hot_ns,status,timing_source\n"
           "0,0,0x1000,36,{v},22,ok,tsc\n" * 1)


def lat_text(vals, source="tsc", hot=22):
    head = "test,line,pa,cpu,latency_ns,hot_ns,status,timing_source\n"
    st = "dev" if source == "fpga" else "ok"
    return head + "".join(
        f"{i},0,0x1000,36,{v},{'' if source == 'fpga' else hot},{st},{source}\n"
        for i, v in enumerate(vals))


PERF_CSV = textwrap.dedent("""\
    S0,1,1000,,uncore_m2m_0/event=0x17,umask=0x01/,1000000000,100.00,,
    S1,1,400,,uncore_m2m_0/event=0x17,umask=0x01/,1000000000,100.00,,
    S1,1,600,,uncore_m2m_1/event=0x17,umask=0x01/,1000000000,100.00,,
    S1,1,4000,,uncore_m2m_0/event=0x24,umask=0x304/,1000000000,100.00,,
    S1,1,6000,,uncore_m2m_1/event=0x24,umask=0x304/,1000000000,100.00,,
    S1,1,7,,uncore_m2m_0/event=0x1a,umask=0x01/,1000000000,100.00,,
    S1,1,<not counted>,,uncore_m2m_2/event=0x1a,umask=0x01/,1000000000,100.00,,
    S1,1,150,,uncore_cha_0/event=0x53,umask=0x01/,1000000000,100.00,,
    S1,1,50,,uncore_cha_1/event=0x53,umask=0x01/,1000000000,100.00,,
    S1,1,800,,uncore_cha_0/event=0x53,umask=0x02/,1000000000,100.00,,
    S1,1,210,,uncore_cha_0/event=0x55,umask=0x1f/,1000000000,100.00,,
    S0,1,900,,uncore_cha_0/event=0x53,umask=0x02/,1000000000,100.00,,
    S0,1,90,,uncore_cha_0/event=0x53,umask=0x01/,1000000000,100.00,,
    S0,1,95,,uncore_cha_0/event=0x55,umask=0x1f/,1000000000,100.00,,
    S0,1,3,,uncore_m2m_0/event=0x24,umask=0x304/,1000000000,100.00,,
    """)

MANIFEST = {
    "git_sha": "deadbeef", "start": "t0", "end": "t1",
    "args": {"reps": 1},
    "rig": {"msr_1a4_before_run": ["20"]},
    "uncore_0x620": {"as_found": {"2": "0x817", "34": "0x817"},
                     "pinned": {"2": "1717", "34": "1717"},
                     "restored": {"2": "817", "34": "817"}},
}


# CELL id -> (median, hot, snp, nosnp, lnd).  The shape H-D2C predicts:
# host exposure 116-84 = 32 with dir=A, 86-84 = 2 with dir=I -> delta +30;
# device exposure 540-475 = 65 both ways -> delta 0.
SYNTH = {
    "B1":  (116.0, 22, 0.90, 0.10, 0.02),
    "B2":  (86.0, 22, 0.05, 0.95, 0.02),
    "B3":  (540.0, None, 0.88, 0.12, 0.02),
    "B4":  (540.0, None, 0.05, 0.92, 0.02),
    "B1r": (116.0, 22, 0.90, 0.10, 0.02),
    "B2r": (86.0, 22, 0.05, 0.95, 0.02),
    "B3r": (540.0, None, 0.88, 0.12, 0.02),
    "B4r": (540.0, None, 0.05, 0.92, 0.02),
    "B5":  (84.0, 22, 0.00, 0.00, 1.00),
    "B6":  (475.0, None, 0.00, 0.00, 1.00),
    "B5s": (80.0, 22, 0.00, 0.00, 1.00),
    "B6s": (470.0, None, 0.00, 0.00, 1.00),
}


def build_run(tmp_path, ambient_d2c=1.0, ambient_imc=100000.0, phase3=True):
    run_dir = tmp_path / "run"
    run_dir.mkdir(parents=True)
    (run_dir / "manifest.json").write_text(json.dumps(MANIFEST))
    for cell in cells.CELLS_B:
        cid, probe = cell["id"], cell["probe"]
        median, hot, snp, nosnp, lnd = SYNTH[cid]
        d = run_dir / "raw" / "armB" / cid / "r1"
        d.mkdir(parents=True)
        occ_k, ins_k = red._red.CLASSES[red.TOR_CLASS[probe]]
        # 230 / 1.00 / 2.3 GHz = 100.0 ns
        (d / "result.rpt").write_text(rpt_text(
            cells.corner_of(cell), 1, median, hot, snp, nosnp, lnd,
            230.0, 1.00, occ_k, ins_k))
        (d / "latencies.csv").write_text(lat_text(
            [median] * 5, "fpga" if probe == "device" else "tsc", hot=hot or 22))
        (d / "run.log").write_text("[bucket] CHA S1C15: collected 16/16 lines (probed 500 of 4096)\n")
    for c in cells.CELLS_A:
        cid, mode = c["id"], c["mode"]
        d = run_dir / "raw" / "armA" / cid / "r1"
        d.mkdir(parents=True)
        if cid == "A4":
            d2c, imc = ambient_d2c, ambient_imc
            txt = (f"S1,1,{d2c},,uncore_m2m_0/event=0x17,umask=0x01/,1e9,100.00,,\n"
                   f"S1,1,{imc},,uncore_m2m_0/event=0x24,umask=0x304/,1e9,100.00,,\n"
                   f"S0,1,{d2c},,uncore_m2m_0/event=0x17,umask=0x01/,1e9,100.00,,\n"
                   f"S0,1,{imc},,uncore_m2m_0/event=0x24,umask=0x304/,1e9,100.00,,\n")
            (d / "perf.csv").write_text(txt)
        else:
            (d / "perf.csv").write_text(PERF_CSV)
        (d / "meta.json").write_text(json.dumps(
            {"ops": 1000, "window_s": 1.0, "dev_avg_ns": -1.0, "mode": mode,
             "cpu_socket": c["cpu"], "node": c["node"]}))
    if phase3:
        for cid in cells.PHASE3_CELLS:
            cell = cells.cell_b(cid)
            median, hot, snp, nosnp, lnd = SYNTH[cid]
            d = run_dir / "raw" / "armB_perf" / cid / "r1"
            d.mkdir(parents=True)
            occ_k, ins_k = red._red.CLASSES["IA"]
            (d / "result.rpt").write_text(rpt_text(
                cells.corner_of(cell), 1, median, hot, snp, nosnp, lnd,
                230.0, 1.00, occ_k, ins_k))
            (d / "latencies.csv").write_text(lat_text([median] * 5))
            (d / "run.log").write_text("")
            (d / "perf.csv").write_text(PERF_CSV)
            (d / "meta.json").write_text(json.dumps({"ops": 1000, "window_s": 1.0}))
    return run_dir


# ── the frozen schema (ds §7) ───────────────────────────────────────────────
def test_schema_is_frozen():
    """The ds pins these columns, in this order.  A silent rename breaks every
    downstream reader, so the list is asserted literally, not derived."""
    assert red.FIELDS == [
        "arm", "cell_id", "corner", "probe", "dir_expected", "rep",
        "median_ns", "p25_ns", "p75_ns", "hot_floor_ns", "frame",
        "cha_index", "bucket_n", "collected_ok",
        "dir_lookup_snp", "dir_lookup_nosnp", "osb_bcst", "snoops_sent_all",
        "snoop_resp_lnd",
        "ins_req", "R_req_ns", "pmon_idle_mode",
        "d2c_nt_dir_per_op", "m2m_imc_rd_per_op",
        "gate_dirstate", "gate_noholder", "gate_cha", "gate_clock",
        "gate_ambient", "gate_devraw",
        "quotable"]


def test_summary_has_the_three_derived_columns():
    for c in ("forward_baseline_ns", "memory_exposure_ns", "delta_a_minus_i_ns"):
        assert c in red.SUMMARY_FIELDS


# ── the matrix (ds §3.1) ────────────────────────────────────────────────────
def test_the_2x2_is_a_2x2():
    """Inside one probe and one I construction, the ONLY thing that differs
    between the A cell and the I cell is --start-node.  If a future edit changes
    anything else, the experiment stops being a controlled comparison."""
    main = [c for c in cells.CELLS_B if c["role"] == "main"]
    assert len(main) == 8                      # 2 probes x 2 dirs x 2 constructions
    assert set(cells.MAIN_2X2.values()) == {c["id"] for c in main}
    for probe in ("host", "device"):
        for ic in ("plain", "read"):
            a = cells.cell_b(cells.MAIN_2X2[(probe, "A", ic)])
            i = cells.cell_b(cells.MAIN_2X2[(probe, "I", ic)])
            assert a["start_node"] != i["start_node"]
            diff = {k for k in a if a[k] != i[k]}
            assert diff == {"id", "start_node", "dir"}, (probe, ic, diff)


def test_corner_names():
    assert cells.corner_of(cells.cell_b("B1")) == "S1.S0_I.S1_R"
    assert cells.corner_of(cells.cell_b("B4")) == "S1.S1_I.CXL_R-shared"
    assert cells.corner_of(cells.cell_b("B5s")) == "S1.S1_S.S1_R"


def test_every_probe_has_both_baseline_families():
    fams = {}
    for c in cells.CELLS_B:
        if c["role"] == "baseline":
            fams.setdefault(c["basefor"], set()).add(c["family"])
    assert fams == {"host": {"M", "S"}, "device": {"M", "S"}}


def test_arm_a_has_a_remote_arm_and_a_second_home():
    """ds §10.3: a NOT_TAKEN counter cannot tell 'refused' from 'never
    eligible'.  A6 is the arm where Direct2UPI rather than Direct2Core is the
    shortcut being asked for, and A5 is the same local read on the other
    socket's home -- without them a zero in d2c_nt_dir is unreadable."""
    a5, a6 = cells.cell_a("A5"), cells.cell_a("A6")
    assert (a5["cpu"], a5["node"]) == ("s0", 0)      # local to S0's home
    assert (a6["cpu"], a6["node"]) == ("s0", 1)      # REMOTE from S1's home
    assert cells.cell_a("A1")["cpu"] == "s1" and cells.cell_a("A1")["node"] == 1


def test_perf_events_are_one_per_box_no_multiplexing():
    """SPR gives each M2M and CHA box 4 programmable counters.  Ask for a fifth
    and perf time-multiplexes, which a ~1-per-op signal cannot survive.  (The
    event spec itself contains a comma, so events are counted by their
    `uncore_<pmu>_N/` prefix, not by splitting the perf string.)"""
    ev = cells.perf_events()
    assert ev.count("uncore_m2m_") == len(cells.M2M_EVENTS) * cells.N_M2M_BOX
    assert ev.count("uncore_cha_") == len(cells.CHA_EVENTS) * cells.N_CHA_BOX
    for box in range(cells.N_M2M_BOX):
        assert ev.count(f"uncore_m2m_{box}/") <= 4, f"m2m box {box} would multiplex"
    for box in range(cells.N_CHA_BOX):
        assert ev.count(f"uncore_cha_{box}/") <= 4, f"cha box {box} would multiplex"
    for _label, spec in cells.M2M_EVENTS + cells.CHA_EVENTS:
        assert spec.startswith("event=0x") and "umask=" in spec
    assert "uncore_cha_" not in cells.perf_events(with_cha=False)


# ── perf parsing ────────────────────────────────────────────────────────────
def test_parse_perf_sums_boxes_per_socket(tmp_path):
    p = tmp_path / "perf.csv"
    p.write_text(PERF_CSV)
    got = red.parse_perf(p)
    assert got["S1"]["d2c_nt_dir"] == 1000.0        # 400 + 600
    assert got["S1"]["m2m_imc_rd"] == 10000.0       # 4000 + 6000
    assert got["S1"]["d2upi_nt_dir"] == 7.0         # <not counted> dropped
    assert got["S0"]["d2c_nt_dir"] == 1000.0
    assert got["S1"]["dir_snp"] == 200.0            # CHA boxes summed too
    assert got["S1"]["dir_nosnp"] == 800.0
    assert got["S1"]["osb"] == 210.0


def test_parse_perf_missing_file_is_empty(tmp_path):
    assert red.parse_perf(tmp_path / "nope.csv") == {}


def test_collected_reads_the_bucket_line(tmp_path):
    p = tmp_path / "run.log"
    p.write_text("noise\n[bucket] CHA S1C15: collected 14/16 lines (probed 500 of 4096)\n")
    assert red.collected(p) == (14, 16)
    p.write_text("nothing here\n")
    assert red.collected(p) is None


# ── the derived columns (ds §6.1) ───────────────────────────────────────────
def test_exposure_and_delta(tmp_path):
    run_dir = build_run(tmp_path)
    rows, summ = red.reduce(run_dir)
    s = {(r["arm"], r["cell_id"]): r for r in summ}
    host_a, host_i = s[("ARM_B", "B1")], s[("ARM_B", "B2")]
    dev_a, dev_i = s[("ARM_B", "B3")], s[("ARM_B", "B4")]
    # baseline is the M-holder family (ds §12.3 keeps S beside it in report.txt)
    assert host_a["forward_baseline_ns"] == "84.0"
    assert dev_a["forward_baseline_ns"] == "475.0"
    assert host_a["memory_exposure_ns"] == "32.0"
    assert host_i["memory_exposure_ns"] == "2.0"
    assert dev_a["memory_exposure_ns"] == "65.0"
    assert dev_i["memory_exposure_ns"] == "65.0"
    assert host_a["delta_a_minus_i_ns"] == "30.0"   # H-D2C's prediction
    assert dev_a["delta_a_minus_i_ns"] == "0.0"


def test_subtraction_never_crosses_frames(tmp_path):
    """ds §2 / §10.4: a host median is TSC, a device median is the FPGA clock.
    The baseline a cell subtracts must carry the same `frame`."""
    run_dir = build_run(tmp_path)
    _rows, summ = red.reduce(run_dir)
    s = {(r["arm"], r["cell_id"]): r for r in summ}
    assert s[("ARM_B", "B1")]["frame"] == s[("ARM_B", "B5")]["frame"] == "tsc"
    assert s[("ARM_B", "B3")]["frame"] == s[("ARM_B", "B6")]["frame"] == "fpga"


# ── the gates (ds §5) ───────────────────────────────────────────────────────
def test_gates_pass_on_a_clean_run(tmp_path):
    run_dir = build_run(tmp_path)
    rows, _ = red.reduce(run_dir)
    for r in rows:
        if r["arm"] == "ARM_B":
            assert r["quotable"] == 1, (r["cell_id"], r)


def test_g1_fails_when_dir_i_is_not_built(tmp_path):
    """ds §10.1 / §5 G1: the in-memory directory bit lives in DRAM ECC, so a
    recycled page can arrive already A.  B2 reading snp instead of nosnp voids
    the row -- 'no difference' must never be read as 'D2C does not exist'."""
    global SYNTH
    keep = SYNTH["B2"]
    SYNTH["B2"] = (86.0, 22, 0.91, 0.09, 0.02)     # still A
    try:
        rows, _ = red.reduce(build_run(tmp_path))
    finally:
        SYNTH["B2"] = keep
    b2 = [r for r in rows if r["cell_id"] == "B2" and r["arm"] == "ARM_B"][0]
    assert b2["gate_dirstate"] == 0 and b2["quotable"] == 0


def test_g2_fails_when_a_holder_is_left_behind(tmp_path):
    global SYNTH
    keep = SYNTH["B1"]
    SYNTH["B1"] = (116.0, 22, 0.90, 0.10, 0.9)     # snoop landed on an owner
    try:
        rows, _ = red.reduce(build_run(tmp_path))
    finally:
        SYNTH["B1"] = keep
    b1 = [r for r in rows if r["cell_id"] == "B1" and r["arm"] == "ARM_B"][0]
    assert b1["gate_noholder"] == 0 and b1["quotable"] == 0


def test_g3_fails_on_an_underfilled_bucket(tmp_path):
    run_dir = build_run(tmp_path)
    (run_dir / "raw/armB/B1/r1/run.log").write_text(
        "[bucket] CHA S1C15: collected 9/16 lines (probed 500 of 4096)\n")
    rows, _ = red.reduce(run_dir)
    b1 = [r for r in rows if r["cell_id"] == "B1" and r["arm"] == "ARM_B"][0]
    assert b1["gate_cha"] == 0 and b1["quotable"] == 0


def test_g4_fails_on_a_downclocked_core(tmp_path):
    """44 ns is the base-clock bracket floor: the corner was not measured at
    turbo and the median is not a protocol number (project_s_state_timing)."""
    global SYNTH
    keep = SYNTH["B1"]
    SYNTH["B1"] = (116.0, 44, 0.90, 0.10, 0.02)
    try:
        rows, _ = red.reduce(build_run(tmp_path))
    finally:
        SYNTH["B1"] = keep
    b1 = [r for r in rows if r["cell_id"] == "B1" and r["arm"] == "ARM_B"][0]
    assert b1["gate_clock"] == 0 and b1["quotable"] == 0


def test_g4_fails_when_the_uncore_was_not_pinned(tmp_path):
    run_dir = build_run(tmp_path)
    man = json.loads((run_dir / "manifest.json").read_text())
    man["uncore_0x620"]["pinned"] = {"2": "817", "34": "817"}   # min != max
    (run_dir / "manifest.json").write_text(json.dumps(man))
    rows, _ = red.reduce(run_dir)
    assert all(r["gate_clock"] == 0 for r in rows if r["arm"].startswith("ARM_B"))


def test_g5_ambient_gate(tmp_path):
    """A4 idle sets one verdict for the whole run; it only blocks rows that
    actually quote a perf number."""
    rows, _ = red.reduce(build_run(tmp_path, ambient_d2c=1.0, ambient_imc=100000.0))
    perf_rows = [r for r in rows if r["d2c_nt_dir_per_op"] != ""]
    assert perf_rows and all(r["gate_ambient"] == 1 for r in perf_rows)
    assert all(r["gate_ambient"] == "na" for r in rows if r["d2c_nt_dir_per_op"] == "")

    rows, _ = red.reduce(build_run(tmp_path / "noisy", ambient_d2c=5000.0, ambient_imc=100000.0))
    perf_rows = [r for r in rows if r["d2c_nt_dir_per_op"] != ""]
    assert perf_rows and all(r["gate_ambient"] == 0 for r in perf_rows)


def test_g6_needs_a_matched_idle_arm_on_a_device_cell(tmp_path):
    """ds §5 G6 / project_device_cell_raw_pmon: without --pmon-idle matched a
    device cell's counters are RAW totals and none of them is per-op."""
    run_dir = build_run(tmp_path)
    p = run_dir / "raw/armB/B3/r1/result.rpt"
    p.write_text(p.read_text().replace("pmon_idle=matched", "pmon_idle=spin"))
    rows, _ = red.reduce(run_dir)
    b3 = [r for r in rows if r["cell_id"] == "B3" and r["arm"] == "ARM_B"][0]
    assert b3["gate_devraw"] == 0 and b3["quotable"] == 0


def test_g6_fails_when_tor_inserts_are_not_one_per_op(tmp_path):
    run_dir = build_run(tmp_path)
    p = run_dir / "raw/armB/B3/r1/result.rpt"
    p.write_text(p.read_text().replace("C15 1.00 s0.00[0.00,0.00] 1.00        1.00",
                                       "C15 0.40 s0.00[0.00,0.00] 1.00        1.00"))
    rows, _ = red.reduce(run_dir)
    b3 = [r for r in rows if r["cell_id"] == "B3" and r["arm"] == "ARM_B"][0]
    assert b3["gate_devraw"] == 0


def test_residency_is_littles_law_at_the_pinned_uncore(tmp_path):
    run_dir = build_run(tmp_path)
    rows, _ = red.reduce(run_dir)
    b1 = [r for r in rows if r["cell_id"] == "B1" and r["arm"] == "ARM_B"][0]
    assert b1["ins_req"] == "1.00"
    assert b1["R_req_ns"] == "100.0"        # 230 / 1.00 / 2.3 GHz


# ── the driver's own refusals (ds §9, §10.7) ────────────────────────────────
def test_driver_refuses_a_package_first_cpu():
    with pytest.raises(SystemExit):
        run.parse_args(["--op-cpu-s1", "32"])


def test_driver_refuses_colliding_s1_cores():
    """keeper == op core turns B5 into an L1 hit; co-sharer == op core does the
    same to B5s.  Both cost a full re-run once (README: 'A diagonal corner
    measures an L1 hit')."""
    with pytest.raises(SystemExit):
        run.parse_args(["--op-cpu-s1", "34"])          # == --cpu-s1
    with pytest.raises(SystemExit):
        run.parse_args(["--cosharer-s1", "36"])        # == --op-cpu-s1


def test_driver_default_cores_are_three_distinct_per_socket():
    a = run.parse_args([])
    assert len({a.cpu_s1, a.op_cpu_s1, a.cosharer_s1}) == 3
    assert len({a.cpu_s0, a.op_cpu_s0, a.cosharer_s0}) == 3


def test_phase3_command_leaves_the_m2m_boxes_to_perf():
    """The binary programs M2M counters 0/1 through PCICFG and resets the box
    per replay window, so a phase-3 cell must not run the CHA calibration and
    must keep its replay as small as main.c allows (it refuses reps < 1).  The
    perf window is closed at the `CASE` marker, before any of it runs."""
    a = run.parse_args([])
    cmd = run.binary_cmd(a, cells.cell_b("B1"), pathlib.Path("/tmp/x"), phase3=True)
    assert "--pmon-cha-calib" not in cmd and "--cha-pin" not in cmd
    assert cmd[cmd.index("--pmon-reps") + 1] == "1"
    assert cmd[cmd.index("--tests") + 1] == str(a.phase3_tests)
    # phase 1 is the opposite: the replay is the whole point there
    cmd1 = run.binary_cmd(a, cells.cell_b("B1"), pathlib.Path("/tmp/x"), phase3=False)
    assert "--pmon-cha-calib" in cmd1
    assert cmd1[cmd1.index("--pmon-reps") + 1] == str(a.pmon_reps)
    assert cmd1[cmd1.index("--tests") + 1] == str(a.tests)


def test_device_cells_ask_for_a_matched_idle_arm():
    a = run.parse_args([])
    for cid in ("B3", "B4", "B6", "B6s"):
        cmd = run.binary_cmd(a, cells.cell_b(cid), pathlib.Path("/tmp/x"))
        assert cmd[cmd.index("--pmon-idle") + 1] == "matched", cid
    for cid in ("B1", "B2", "B5", "B5s"):
        assert "--pmon-idle" not in run.binary_cmd(a, cells.cell_b(cid), pathlib.Path("/tmp/x"))


def test_host_cells_get_an_explicit_op_cpu():
    a = run.parse_args([])
    for cid in ("B1", "B2", "B5", "B5s"):
        cmd = run.binary_cmd(a, cells.cell_b(cid), pathlib.Path("/tmp/x"))
        assert cmd[cmd.index("--op-cpu") + 1] == str(a.op_cpu_s1), cid


def test_prefetch_restore_writes_back_what_was_read(monkeypatch):
    """CLAUDE.md: this host reads back 0x20, so 'restore' must not write 0x0 --
    that would ENABLE the AMP prefetcher and change the machine."""
    seen = []
    monkeypatch.setattr(run.subprocess, "run",
                        lambda cmd, **kw: seen.append(cmd) or type("R", (), {"stdout": "", "returncode": 0})())
    run.prefetch_restore({36: "20", 38: "0"})
    assert ["wrmsr", "-p", "36", "0x1a4", "0x20"] in seen
    assert ["wrmsr", "-p", "38", "0x1a4", "0x0"] in seen


def test_result_csv_round_trips(tmp_path):
    run_dir = build_run(tmp_path)
    red.reduce(run_dir)
    with open(run_dir / "result.csv", newline="") as fh:
        r = csv.DictReader(fh)
        assert r.fieldnames == red.FIELDS
        assert sum(1 for _ in r) > 0
    with open(run_dir / "summary.csv", newline="") as fh:
        assert csv.DictReader(fh).fieldnames == red.SUMMARY_FIELDS
    assert "d2c_return_path" in (run_dir / "report.txt").read_text()


def test_arm_a_rows_carry_the_directory_readout(tmp_path):
    """The whole point of adding the CHA events to the perf bracket: an ARM_A
    row's dir_lookup_* columns come from the SAME window as its d2c_nt_dir, so
    ds §10.2's seam is measured rather than joined across phases."""
    rows, _ = red.reduce(build_run(tmp_path))
    a1 = [r for r in rows if r["cell_id"] == "A1"][0]
    assert a1["dir_lookup_snp"] == "0.2000"      # (150+50)/1000 on S1
    assert a1["dir_lookup_nosnp"] == "0.8000"
    assert a1["osb_bcst"] == "0.2100"
    assert a1["d2c_nt_dir_per_op"] == "1.0000"   # (400+600)/1000


def test_arm_a_reads_its_own_home_socket(tmp_path):
    """A5 runs on node 0, so its counters must be read on S0.  Reading S1 for
    every arm would silently report another socket's ambient as the result."""
    rows, _ = red.reduce(build_run(tmp_path))
    a5 = [r for r in rows if r["cell_id"] == "A5"][0]
    assert a5["dir_lookup_nosnp"] == "0.9000"    # the S0 line of PERF_CSV
    assert a5["m2m_imc_rd_per_op"] == "0.0030"


def test_g1_is_exempt_for_a_remote_requester(tmp_path):
    """DIR_LOOKUP.SNP asks 'must the OTHER socket be snooped'.  For a remote
    requester the other socket IS the requester, so the counter reads NO_SNP
    whatever the directory holds -- gating A6 on it would fail a good run."""
    rows, _ = red.reduce(build_run(tmp_path))
    a6 = [r for r in rows if r["cell_id"] == "A6"][0]
    assert a6["dir_expected"] == "A"
    assert a6["gate_dirstate"] == "na"
    a1 = [r for r in rows if r["cell_id"] == "A1"][0]
    assert a1["gate_dirstate"] in (0, 1)         # local: the gate applies


def test_i_construct_reaches_the_command_only_when_it_is_not_plain():
    a = run.parse_args([])
    plain = run.binary_cmd(a, cells.cell_b("B1"), pathlib.Path("/tmp/x"))
    assert "--i-construct" not in plain
    read = run.binary_cmd(a, cells.cell_b("B1r"), pathlib.Path("/tmp/x"))
    assert read[read.index("--i-construct") + 1] == "read"
    # ... and the two differ ONLY by that flag
    assert [t for t in read if t not in ("--i-construct", "read")] == \
           [t.replace("/B1r/", "/B1/") for t in plain]


def test_delta_is_never_computed_across_two_i_constructions(tmp_path):
    """A plain cell minus a read cell would be two experiments differenced."""
    _rows, summ = red.reduce(build_run(tmp_path))
    for r in summ:
        if r["delta_a_minus_i_ns"]:
            probe, ic = r["probe"], r["i_construct"]
            assert cells.MAIN_2X2[(probe, "A", ic)] == r["cell_id"]
            assert cells.MAIN_2X2[(probe, "I", ic)] != r["cell_id"]


def test_arm_a_commands_pick_the_right_socket():
    a = run.parse_args([])
    for cid, want_cpu, want_node in (("A1", a.op_cpu_s1, "1"), ("A5", a.op_cpu_s0, "0"),
                                     ("A6", a.op_cpu_s0, "1")):
        cmd = run.arm_a_cmd(a, cells.cell_a(cid))
        assert cmd[3] == str(want_cpu) and cmd[4] == want_node, (cid, cmd)
