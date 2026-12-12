"""Reducer + driver tests for fwd_hitme_breakdown, on synthetic data only.

Run by `make check` via `python3 -m pytest python -q`. pytest only: no numpy,
no matplotlib, no root, no rig (tests/unit/README.md).
"""
import csv, importlib.util, pathlib, textwrap

HERE = pathlib.Path(__file__).resolve().parent

def _load(name):
    spec = importlib.util.spec_from_file_location(name, HERE / f"{name}.py")
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m

red = _load("reduce_fwd_hitme")

# ds §7, verbatim. A column added on one side only shifts every later field.
DS_COLS = ("run_id,rep,order_idx,corner,home,start_node,start_state,op_node,op,dev_hint,"
           "m_construct,seed_cpu_s0,seed_cpu_s1,op_cpu,cha_pin,bucket_n,tests,iters,samples,"
           "median_ns,p25_ns,p75_ns,min_ns,hot_floor_ns,timing_source,mismatches,"
           "bimodal,mode_lo_ns,mode_hi_ns,frac_lo,"
           "hitme_lookup,hitme_hit,dir_lookup_snp,dir_lookup_nosnp,osb_bcst,snoops_sent_all,"
           "req_rd_local,s0_tor_ipq,sf_h,dir_update,imc_reads,imc_writes,"
           "hitme_verdict,gate_bits,rc").split(",")

RPT = textwrap.dedent("""\
    ==== cacheline_state_latency ====
    case: S1.S0_M.S1_R
    home=S1(node1) start=M@S0(cpu2) op=R@S1(cpu36)
    tests=8 iters=64 seed=0 pmon_reps=2 pmon_raw=0 tsc_per_ns=2.0000 sweep=scan
    host-M construction: fwd (home-socket pre-store on cpu34, then start-node store on cpu2: the RFO is served by a forward -> HitMe entry expected)
    timed: samples=512 median_ns=159.0 min_ns=117 max_ns=2635
    timed_hot_floor: samples=512 median_ns=22 min_ns=20 max_ns=24 (immediate re-measure of each line; bracket floor + hit)
    """)

CALIB = textwrap.dedent("""\
    ==== single-CHA noise check (all-CHA sum vs single hottest CHA vs calibrated fixed home CHA; mean s=stddev[min,max] over 2 reps) ====
      calibrated home CHA index [PA-hash(hammer)]: C15  (home socket S1; read on BOTH sockets; calib cols = 10%-trimmed mean[p10,p90] over 2 reps; per-op = (N-summed)/N)
      cha-bucket: N=16 lines on the home CHA per window
      figure                 sum_all_CHA(both)          top1_CHA(per-rep max)        calib_S0(idx)            calib_S1(idx)            ratio_top1  ratio_calib
      dir_lookup_snp         3.0 s1.00[2,4]             S1C15 2.0 s0.50[1,3]         C15 0.02 s0.01[0.00,0.05] C15 0.03 s0.02[0.00,0.06] 1.00        1.00
      hitme_lookup           17.0 s1.00[16,18]          S1C15 16.0 s0.50[15,17]      C15 0.01 s0.01[0.00,0.02] C15 0.98 s0.02[0.95,1.00] 1.00        1.00
      hitme_hit              17.0 s1.00[16,18]          S1C15 16.0 s0.50[15,17]      C15 0.00 s0.00[0.00,0.00] C15 0.97 s0.02[0.94,1.00] 1.00        1.00
      osb_bcst               18.0 s1.00[16,18]          S1C15 16.0 s0.50[15,17]      C15 0.00 s0.00[0.00,0.00] C15 1.01 s0.02[0.98,1.03] 1.00        1.00
      snoops_sent_all        18.0 s1.00[16,18]          S1C15 16.0 s0.50[15,17]      C15 0.00 s0.00[0.00,0.00] C15 1.00 s0.02[0.98,1.03] 1.00        1.00
      tor_ipq                18.0 s1.00[16,18]          S0C15 16.0 s0.50[15,17]      C15 1.00 s0.02[0.98,1.03] C15 0.00 s0.00[0.00,0.00] 1.00        1.00
    """)

MARKERS = ("PMON case=S1.S0_M.S1_R pmon_reps=2 replay_samples=16 hitme_hit=15.5[15,16] "
           "hitme_hit_s0=0.0[0,0] hitme_hit_s1=15.5[15,16] imc_reads=0.5[0,1] imc_reads_s0=0.0[0,0] "
           "imc_reads_s1=0.5[0,1] imc_writes=16.0[15,17] imc_writes_s0=0.0[0,0] imc_writes_s1=16.0[15,17] "
           "top_socket=1 top_cha=15 top_cha_net=15.5\n")

def test_result_cols_match_ds():
    assert red.RESULT_COLS == DS_COLS

def test_parse_rpt():
    d = red.parse_rpt(RPT)
    assert d["corner"] == "S1.S0_M.S1_R" and d["m_construct"] == "fwd"
    assert d["median_ns"] == 159.0 and d["hot_floor_ns"] == 22 and d["samples"] == 512
    assert d["seed_cpu"] == 2 and d["op_cpu"] == 36 and d["timing_source"] == "tsc"
    assert d["tests"] == 8 and d["iters"] == 64

def test_parse_calib_reads_home_socket_column_and_s0_ipq():
    c = red.parse_calib(CALIB)
    assert c["cha_pin"] == 15 and c["home_sock"] == 1 and c["bucket_n"] == 16
    assert abs(c["hitme_hit"] - 0.97) < 1e-9          # S1 column (home socket)
    assert abs(c["s0_tor_ipq"] - 1.00) < 1e-9         # S0 column of the same index
    assert abs(c["dir_lookup_snp"] - 0.03) < 1e-9

def test_calib_and_timed_live_in_one_result_rpt():
    """The binary writes ONE report: main.c opens result.rpt and
    pmon_report_cha_noise() appends the calib table to the same FILE*.  There is
    no result_calib.rpt, so both parsers must survive the concatenated text."""
    both = RPT + "\n" + CALIB
    assert red.parse_rpt(both)["median_ns"] == 159.0
    assert red.parse_calib(both)["cha_pin"] == 15

def test_parse_markers_imc_per_op():
    d = red.parse_markers(MARKERS, home_sock=1)
    assert abs(d["imc_writes"] - 1.0) < 1e-9          # 16.0 / replay_samples 16
    assert abs(d["imc_reads"] - 0.5 / 16) < 1e-9

def test_verdict():
    assert red.verdict(hit=0.97, dl_snp=0.03, dl_nosnp=0.0, lookup=0.98) == "hit"
    assert red.verdict(hit=0.02, dl_snp=0.95, dl_nosnp=0.0, lookup=0.99) == "miss"
    assert red.verdict(hit=0.5, dl_snp=0.5, dl_nosnp=0.0, lookup=0.99) == "ambiguous"
    assert red.verdict(hit=0.97, dl_snp=0.03, dl_nosnp=0.0, lookup=0.3) == "ambiguous"  # G2: lookup < 0.9

def test_bimodal_two_clusters():
    ns = [180 + (i % 7) for i in range(700)] + [330 + (i % 9) for i in range(300)]
    b = red.bimodal(ns)
    assert b["bimodal"] == 1 and 175 <= b["mode_lo_ns"] <= 190 and 325 <= b["mode_hi_ns"] <= 340
    assert abs(b["frac_lo"] - 0.7) < 0.02

def test_bimodal_single_cluster_and_small_tail():
    assert red.bimodal([159 + (i % 11) for i in range(1000)])["bimodal"] == 0
    # a 5 % tail 300 ns away is NOT a mode (ds G6: each cluster >= 10 %)
    assert red.bimodal([159] * 950 + [460] * 50)["bimodal"] == 0

def test_gate_bits_positions():
    row = dict(hot_floor_ns=22, timing_source="tsc", hitme_verdict="hit", snoops_sent_all=1.0,
               osb_bcst=1.0, mismatches=0, rc=0, samples=512, tests=8, iters=64,
               req_rd_local=1.0, s0_tor_ipq=1.0, bimodal=0, bucket_n=16, cha_pin=15,
               dcoh_drift=0, corner="S1.S0_M.S1_R", m_construct="fwd", bucket_wanted=16)
    assert red.gate_bits(row) == 0
    row["hot_floor_ns"] = 44;            assert red.gate_bits(row) & red.G1
    row["hot_floor_ns"] = 22
    row["hitme_verdict"] = "ambiguous";  assert red.gate_bits(row) & red.G2
    row["hitme_verdict"] = "hit"
    row["osb_bcst"] = 0.2;               assert red.gate_bits(row) & red.G3
    row["osb_bcst"] = 1.0
    row["mismatches"] = 3;               assert red.gate_bits(row) & red.G4
    row["mismatches"] = 0
    row["bucket_n"] = 9;                 assert red.gate_bits(row) & red.G7

def test_segments_bookkeeping():
    med = {("S1.S0_M.S1_R", "dram"): 159, ("S1.S0_M.S1_R", "fwd"): 158,
           ("S1.S0_M.CXL_R-shared", "dram"): 620, ("S1.S0_M.CXL_R-shared", "fwd"): 619,
           ("S1.CXL_E.CXL_R-nc", "dram"): 120, ("S1.S1_S.CXL_R-nc", "dram"): 310,
           ("S1.S1_S.CXL_R-shared", "dram"): 437}
    segs = red.segments_from_medians(med)
    host_gdir = [s for s in segs if s["bar"] == "InterC GDir"]
    # the holder bundle is ONE segment again since 2026-09-01: the 22+16 split
    # is retracted, and the requester's own visit is named "tor", not "uncore".
    assert [s["bucket"] for s in host_gdir] == ["tor", "gdir", "upi", "snp"]
    assert [s["parallel"] for s in host_gdir] == [0, 1, 0, 0]
    assert host_gdir[0]["model"] == 22 + 64 + 38          # the parallel GDir is NOT summed
    # the retraction must not move the total: the holder bundle is event 21's 38 ns.
    assert red.T_SNP == 38
    assert host_gdir[0]["measured"] == 159 - 25 and host_gdir[0]["residual"] == (124 - 134)
    dev_hit = [s for s in segs if s["bar"] == "InterC/D HitMe"]
    # D8i (2026-09-03): the DEVICE bar carries the GDir Update 50 after the
    # snoop; the host bar above does not.  Canon, not fitted: T_DIRUPD == T_MEMWR.
    assert [s["bucket"] for s in dev_hit] == ["hmc_rd", "link", "tor", "upi", "snp", "gdir_upd", "hmc_fill"]
    assert red.T_DIRUPD == red.T_MEMWR == 50
    assert dev_hit[0]["model"] == 120 + (310 - 120 - 22) + 22 + 64 + 38 + 50 + (437 - 310)
    assert dev_hit[0]["measured"] == 619 - 3

drv = _load("run_fwd_hitme")

def test_matrix_is_the_ds_twelve():
    keys = [drv.cell_key(c) for c in drv.CELLS]
    assert len(keys) == 12 == len(set(keys))
    fwd = [c for c in drv.CELLS if c[8] == "fwd"]
    assert len(fwd) == 3 and all(c[3] == "S0" and c[4] == "M" for c in fwd)   # ds §3.3: twins are dram only
    assert all(c[2] == "S1" for c in drv.CELLS)                                # home fixed to S1

def test_order_keeps_the_dram_fwd_pair_adjacent_and_varies_by_rep():
    o1 = [drv.cell_key(c) for c in drv.order_for_rep(drv.CELLS, 1, 0)]
    o2 = [drv.cell_key(c) for c in drv.order_for_rep(drv.CELLS, 2, 0)]
    assert sorted(o1) == sorted(o2) and o1 != o2
    for corner in ("S1.S0_M.S1_R", "S1.S0_M.CXL_R-shared", "S1.S0_M.CXL_R-nc"):
        assert abs(o1.index(corner + "@dram") - o1.index(corner + "@fwd")) == 1

def test_binary_cmd_carries_roles_cha_and_construction():
    a = drv.parse_args(["--dry-run"])
    host = " ".join(drv.binary_cmd(a, drv.CELLS[1], "/tmp/x"))
    assert "--m-construct fwd" in host and "--pmon-cha-calib --cha-pin 15 --cha-bucket 16" in host
    assert "--cpu-s0 2 --cpu-s1 34" in host and "--op-cpu 36" in host
    assert "--prefetch off" in host and "--freq-pin on" in host and "--s-construct two_core" in host
    dev = " ".join(drv.binary_cmd(a, drv.CELLS[2], "/tmp/x"))
    assert "--dev-rd-hint shared" in dev and "--op-cpu" not in dev and "--m-construct dram" in dev

def test_no_measured_role_on_a_package_first_cpu():
    a = drv.parse_args(["--dry-run"])
    roles = (a.cpu_s0, a.cpu_s1, a.op_cpu_s0, a.op_cpu_s1)
    assert 0 not in roles and 32 not in roles

def test_smoke_shrinks_the_run():
    a = drv.parse_args(["--dry-run", "--smoke"])
    assert a.reps == 1 and a.tests == 8 and a.pmon_reps == 2 and a.cells == [1, 2, 3, 4]

def test_g5_counter_clauses_are_scoped_to_the_bar_corners():
    """MEASURED 2026-08-28 (run 20260828_0630): req_rd_local is a WORK-IDLE net,
    so on a corner whose holder sits on the HOME socket the construction's own
    RFO cancels and the figure reads 0.30-0.56/op with the measurement perfectly
    healthy.  Scoping the clause is what keeps those twins in cell_medians(), and
    without them segments() has no bars to build."""
    twin = dict(hot_floor_ns=22, timing_source="tsc", hitme_verdict="miss", snoops_sent_all=0.0,
                osb_bcst=0.0, mismatches=0, rc=0, samples=512, tests=8, iters=64,
                req_rd_local=0.30, s0_tor_ipq=0.05, bimodal=0, bucket_n=16, cha_pin=15,
                dcoh_drift=0, corner="S1.S1_M.S1_R", m_construct="dram", bucket_wanted=16)
    assert red.gate_bits(twin) == 0                      # a twin is never judged by them
    bar = dict(twin, corner="S1.S0_M.S1_R", snoops_sent_all=1.0, osb_bcst=1.0)
    assert red.gate_bits(bar) & red.G5                   # on a bar corner it still fires
    assert red.gate_bits(dict(bar, req_rd_local=1.0, s0_tor_ipq=1.0)) == 0
    assert red.gate_bits(dict(twin, rc=1)) & red.G5      # rc/samples stay universal
    assert red.gate_bits(dict(twin, samples=511)) & red.G5
