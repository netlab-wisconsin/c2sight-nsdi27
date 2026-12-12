"""Pure checks on the partial-write remeasurement plan and its reducers.
No hardware, no root.

The plan is the frozen statement of what the campaign will run, so these tests
pin the properties that would otherwise only be discovered by a bad run: the
cell counts the 09-11 design spec fixes, the opcode mapping, the two keys
(topology vs profile) that keep the old Path 3s and the HB DRAM control apart,
the command lines the actors receive, and the reducers' refusals -- a wrong
port, a wrong mask, a planned count standing in for a measured one.
"""
import csv
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python/experiments/partial_write_paths"))
import plan as P                                            # noqa: E402
import reduce_partial_write as R                            # noqa: E402

HDM = 2


def completed(phase, reps=3):
    return [P.complete_cell(c, hdm_node=HDM) for c in P.cells(phase, reps)]


# ---- the matrix the design spec fixes (ds §4) ---------------------------
@pytest.mark.parametrize("phase,n", [("lat", 336), ("bw", 384),
                                     ("ladder", 864), ("holder", 18),
                                     ("hb_stream", 48)])
def test_cell_counts_match_the_spec(phase, n):
    assert len(completed(phase)) == n


def test_formal_total_is_1650():
    assert sum(len(completed(p)) for p in P.FORMAL_PHASES) == 1650


def test_se_fill_is_a_separate_48_cell_plain_latency_matrix():
    cells = completed("lat_se")
    assert len(cells) == 48
    assert {c["topology_id"] for c in cells} == {
        "ls_ls_s", "ls_ls_e", "ls_rs_s", "ls_rs_e"}
    assert {c["mask_id"] for c in cells} == {"lo63", "full64"}
    assert {c["timing_mode"] for c in cells} == {"plain"}
    assert len({c["case_id"] for c in cells}) == 48


def test_se_fill_byte_gate_covers_the_exact_16_start_state_cells():
    cells = [P.complete_cell(c, HDM) for c in P.se_smoke_cells()]
    assert len(cells) == 16
    for c in cells:
        argv = P.command(c, "/tmp/x")
        state = P.TOPOLOGY[c["topology_id"]]["state"]
        assert argv[argv.index("--start-state") + 1] == state
        if state == "S":
            assert argv[argv.index("--s-construct") + 1] == "two_core"
            assert "--cosharer-cpu" in argv


def test_se_latency_command_records_the_two_core_construction():
    cells = completed("lat_se", 1)
    for c in cells:
        argv = P.command(c, "/tmp/x")
        state = P.TOPOLOGY[c["topology_id"]]["state"]
        if state == "S":
            assert argv[argv.index("--s-construct") + 1] == "two_core"
            assert argv[argv.index("--cosharer-s0") + 1] == str(P.SE_COSHARER["RS"])
            assert argv[argv.index("--cosharer-s1") + 1] == str(P.SE_COSHARER["LS"])
        else:
            assert "--s-construct" not in argv


def test_seven_latency_topologies_and_eight_profiles():
    assert len(P.TOPOLOGIES) == 7
    assert len(P.PROFILES) == 8
    assert {c["topology_id"] for c in completed("lat", 1)} == set(P.TOPOLOGIES)
    assert {c["profile_id"] for c in completed("bw", 1)} == set(P.PROFILES)


def test_smoke_covers_7_topologies_x_2_hints_x_6_masks_x_3_port_modes():
    cells = completed("smoke", reps=1)
    main = [c for c in cells if c["port_mode"] != "both_xmask"]
    assert len(main) == 7 * 2 * 6 * 3
    assert {c["port_mode"] for c in main} == {"p1", "p0", "both"}
    # the different-mask two-port check, one per topology x hint
    x = [c for c in cells if c["port_mode"] == "both_xmask"]
    assert len(x) == 14 and all(c["p0_mask_id"] != c["mask_id"] for c in x)
    # host DRAM runs first -- minimal HDM exposure
    first_hdm = min(i for i, c in enumerate(cells)
                    if P.is_hdm_topology(c["topology_id"]))
    assert all(not P.is_hdm_topology(c["topology_id"])
               for c in cells[:first_hdm])


def test_smoke_dispatches_the_byte_checker_not_bw_run():
    # The 09-10 runner's --phase smoke ran bw_run: a BW smoke, no bytes read.
    for c in completed("smoke", reps=1):
        argv = P.command(c, "/tmp/x")
        assert argv[0].endswith("bin/pw_bytes_test")
        assert "bw_run" not in " ".join(argv)
        port = argv[argv.index("--port") + 1]
        assert port == ("both" if c["port_mode"].startswith("both")
                        else c["port_mode"])
        t = P.TOPOLOGY[c["topology_id"]]
        assert argv[argv.index("--target") + 1] == (
            "hdm" if t["home"] == "HDM" else "dram")
        # an HDM run must never name a NUMA node: the checker proves the PA
        assert ("--node" in argv) == (t["home"] != "HDM")


def test_ladder_covers_every_partial_mask():
    # ds §4: no mask may borrow lo8's saturation evidence
    masks = {c["mask_id"] for c in completed("ladder", 1)}
    assert masks == set(P.PARTIAL_MASKS)
    assert all(c["rung_mops"] > 0 for c in completed("ladder", 1))


def test_ladder_low_adds_rungs_10_and_25_where_the_knee_is_below_50():
    cells = [P.complete_cell(c, HDM) for c in P.ladder_low_cells()]
    assert len(cells) == 2 * 2 * 3 * 2 * 3
    assert {c["rung_mops"] for c in cells} == {10, 25}
    assert {c["profile_id"] for c in cells} == {"hb_hdm_m", "hb_hdm_i"}
    assert all(c["mask_id"] in P.PARTIAL_MASKS and c["ports"] == 2
               for c in cells)
    assert len({c["case_id"] for c in cells}) == len(cells)


def test_pmon_cells_replay_lo8_and_full64_against_a_matched_idle():
    cells = [P.complete_cell(c, HDM) for c in P.pmon_cells()]
    assert len(cells) == 7 * 2 * 2
    for c in cells:
        argv = P.command(c, "/tmp/x")
        assert argv[argv.index("--pmon-reps") + 1] == str(P.PMON_REPS)
        assert argv[argv.index("--pmon-idle") + 1] == "matched"
        assert argv[argv.index("--tests") + 1] == str(P.PMON_TESTS)
        assert c["samples"] == P.PMON_TESTS * P.LAT_ITERS
    # the formal latency cells never pay for a replay
    argv = P.command(completed("lat", 1)[0], "/tmp/x")
    assert argv[argv.index("--pmon-reps") + 1] == "0"


def test_parse_pmon_reads_mean_min_max_and_ignores_other_lines():
    line = ("PMON case=X pmon_reps=5 replay_samples=1024 "
            "imc_cas_rd=1030.4[1001,1060] imc_cas_rd_s0=0.0[0,0] "
            "snoops_sent_all=-2.5[0,3] top_socket=1 top_cha=4 top_cha_net=7.0")
    meta, vals = R.parse_pmon("CASE case=X status=OK\n" + line + "\n")
    assert meta["replay_samples"] == "1024" and meta["pmon_reps"] == "5"
    assert vals["imc_cas_rd"] == (1030.4, 1001.0, 1060.0)
    assert vals["snoops_sent_all"][0] == -2.5
    assert "top_cha_net" not in vals
    assert R.parse_pmon("no pmon here") == (None, {})


def test_ladder_is_ascending_inside_each_block():
    cells = completed("ladder", 1)
    for i in range(0, len(cells), len(P.RUNGS)):
        block = cells[i:i + len(P.RUNGS)]
        assert [c["rung_mops"] for c in block] == list(P.RUNGS)
        assert len({(c["profile_id"], c["hint"], c["mask_id"])
                    for c in block}) == 1


def test_order_is_fixed_and_differs_between_reps():
    a = [c["case_id"] for c in completed("bw", 3)]
    b = [c["case_id"] for c in completed("bw", 3)]
    assert a == b
    r1 = [(c["profile_id"], c["hint"]) for c in completed("bw", 3)
          if c["rep"] == 1]
    r2 = [(c["profile_id"], c["hint"]) for c in completed("bw", 3)
          if c["rep"] == 2]
    assert r1 != r2


def test_bw_runs_the_lo8_full64_pair_before_the_other_masks():
    for rep in (1, 2, 3):
        masks = [c["mask_id"] for c in completed("bw", 3) if c["rep"] == rep]
        last_anchor = max(i for i, m in enumerate(masks)
                          if m in ("lo8", "full64"))
        first_other = min(i for i, m in enumerate(masks)
                          if m in ("lo32", "lo63"))
        assert last_anchor < first_other


# ---- opcode naming -------------------------------------------------------
def test_the_strobe_selects_the_opcode_on_dram_only():
    assert P.op_expected("nc", "full64") == "WOWrInvF"
    assert P.op_expected("nc", "lo8") == "WOWrInv"
    assert P.op_expected("nc_push", "full64") == "ItoMWr"
    assert P.op_expected("nc_push", "lo63") == "WrInv"
    assert P.op_expected("nc", "lo8", hdm=True) == "NA"


def test_hdm_rows_claim_interface_only():
    for c in completed("bw", 1) + completed("lat", 1):
        if P.is_hdm_topology(c["topology_id"]):
            assert c["opcode_evidence"] == "interface_only"
            assert c["op_expected"] == "NA"
            assert c["home_node"] == HDM
        else:
            assert c["opcode_evidence"] == "ip_mapping"
        assert c["bias_mode"] == "host_bias"


def test_write_bytes_is_popcount():
    for mask_id, (w, nbytes) in P.MASKS.items():
        assert bin(w).count("1") == nbytes, mask_id


# ---- the two keys -----------------------------------------------------------
def test_two_profiles_share_ls_rs_m_but_not_a_bw_key():
    a, b = P.PROFILE["p3_lat_control"], P.PROFILE["hb_dram_m"]
    assert a["topology"] == b["topology"] == "ls_rs_m"
    assert (a["placement"], a["window"]) != (b["placement"], b["window"])
    assert P.LAT_SOURCE["p3_lat_control"] == P.LAT_SOURCE["hb_dram_m"]
    assert "profile_id" in P.KEY and "profile_id" in P.GROUP


def test_the_two_old_path3s_stay_distinct():
    assert P.PROFILE["p3"]["topology"] == "rs_rs_m"
    assert P.TOPOLOGY["ls_rs_m"]["lat_path"] == "P3"
    assert P.TOPOLOGY["rs_rs_m"]["lat_path"] == "NA"


def test_case_ids_are_unique():
    for phase in P.FORMAL_PHASES + ("smoke",):
        ids = [c["case_id"] for c in completed(phase)]
        assert len(ids) == len(set(ids)), phase


def test_keys_are_unique():
    for phase in P.FORMAL_PHASES:
        keys = [tuple(c[k] for k in P.KEY) for c in completed(phase)]
        assert len(keys) == len(set(keys)), phase


# ---- the command lines ------------------------------------------------------
def test_bw_command_carries_mask_target_and_hdm_gate():
    for c in completed("bw", 1) + completed("hb_stream", 1):
        argv = P.command(c, "/tmp/x.csv")
        assert argv[argv.index("--wstrb") + 1] == c["mask_id"]
        assert argv[argv.index("--dir") + 1] == "wr"
        tgt = P.PROFILE[c["profile_id"]]["target"]
        assert argv[argv.index("--target") + 1] == tgt
        assert ("--allow-device-hdm" in argv) == (tgt == "hdm")
        assert "--device-bias" not in argv
        setup = argv[argv.index("--setup") + 1]
        if c["placement"] == "stream":
            assert setup == ("cold_hdm" if tgt == "hdm" else "cold")
            assert "--repeat-with-setup" not in argv
        else:
            assert argv[argv.index("--repeat-with-setup") + 1] == "50"
            assert argv[argv.index("--repeat-warmup-ms") + 1] == "3000"


def test_hb_profiles_follow_the_hb_construction():
    c = [x for x in completed("bw", 1) if x["profile_id"] == "hb_hdm_m"][0]
    argv = P.command(c, "/tmp/x.csv")
    assert argv[argv.index("--setup") + 1] == "host_dirty_split:8:0,1,2,3,4,5,6,7"
    assert argv[argv.index("--window-bytes") + 1] == str(8 << 20)
    c = [x for x in completed("bw", 1) if x["profile_id"] == "hb_hdm_i"][0]
    argv = P.command(c, "/tmp/x.csv")
    # cold I is rebuilt every round and consumed once -- never one flush and a
    # looping small working set (ds §3)
    assert argv[argv.index("--setup") + 1] == "cold_hdm"
    assert argv[argv.index("--loops") + 1] == "1"


def test_latency_command_is_per_op_with_its_own_control_core():
    for c in completed("lat", 1):
        argv = P.command(c, "/tmp/out")
        assert argv[argv.index("--dev-batch") + 1] == "off"
        assert argv[argv.index("--op-cpu") + 1] == str(P.CTRL_CPU)
        assert argv[argv.index("--op-node") + 1] == "CXL"
        assert argv[argv.index("--wstrb") + 1] == c["mask_id"]
        assert argv[argv.index("--timing-mode") + 1] == c["timing_mode"]
        # the old runner passed --op-cpu-s0/--op-cpu-s1, which do not exist
        assert "--op-cpu-s0" not in argv and "--op-cpu-s1" not in argv
        home = argv[argv.index("--home") + 1]
        assert home == {"LS": "S1", "RS": "S0", "HDM": "HDM"}[
            P.TOPOLOGY[c["topology_id"]]["home"]]
        assert c["timer_frame"].startswith("task_cycles")
        assert c["samples"] >= 10240


def test_control_core_is_not_a_holder_or_a_sibling():
    holders = set(P.LAT_CPU.values())
    for p in P.PROFILE.values():
        holders |= set(p["cpus"])
    for cpu in holders:
        assert P.CTRL_CPU not in (cpu, cpu + 64, cpu - 64)


def test_stream_loops_give_a_one_second_frame_at_the_upper_bound():
    for phase in ("bw", "ladder", "hb_stream"):
        for c in completed(phase, 1):
            if c["placement"] != "stream":
                continue
            rate = min(c["rung_mops"] or 1e9, 400.0 * c["ports"]) * 1e6
            assert P.expected_ops(c) / rate >= 1.0, c["case_id"]


def test_pilot_rates_shrink_loops_but_keep_the_frame():
    c = [x for x in P.cells("bw", 1) if x["profile_id"] == "p2"
         and x["mask_id"] == "lo8" and x["ports"] == 2][0]
    rates = {P.stream_rate_key(c): 100.0}
    slow = P.complete_cell(c, HDM, rates)
    fast = P.complete_cell(c, HDM)
    assert slow["loops"] < fast["loops"]
    assert P.expected_ops(slow) / (1.15 * 100e6) >= 1.0


# ---- schema ---------------------------------------------------------------
def test_schema_v2_keeps_every_v1_field_and_appends_the_ds_list():
    assert P.SCHEMA_VERSION == 2
    assert P.FIELDS[:len(P.FIELDS_V1)] == P.FIELDS_V1
    assert len(P.FIELDS) == len(set(P.FIELDS))
    for k in ("profile_id", "pw_pbeats_p0", "completed_p0", "actual_samples",
              "saturation_status", "operating_point"):
        assert k in P.FIELDS
    for k in P.KEY:
        assert k in P.FIELDS


# ---- reducers: the refusals that stop a false measurement --------------------
def bw_cell(profile="p2", mask="lo8", ports=2):
    c = [x for x in P.cells("bw", 1) if x["profile_id"] == profile
         and x["mask_id"] == mask and x["ports"] == ports][0]
    return P.complete_cell(c, HDM)


def good_notes(c):
    done = P.expected_ops(c)
    per = {1: done - done // 2, 0: done // 2} if c["ports"] == 2 else {1: done, 0: 0}
    partial = c["mask_id"] != "full64"
    n = {"err": "0", "hw_s": "1.5", "wall_s": "1.51", "bstat_ok": "1",
         "bstat_ops_done": str(done), "hugetlb": "1",
         "node": str(c["home_node"]),
         "target_hdm": "1" if c["target_kind"] == "hdm" else "0",
         "d2h_bypass": "0", "mask_id": c["mask_id"], "pw_ok": "1",
         "bstat_p0": "engaged" if c["ports"] == 2 else "never_offered",
         "dev_flush_post": "ok" if c["target_kind"] == "hdm" else "skipped"}
    for p in (1, 0):
        for ch in ("aw", "w", "b"):
            n["bstat_p%d_%s_fire" % (p, ch)] = str(per[p])
        n["pw_pbeats_p%d" % p] = str(per[p] if partial else 0)
        n["pw_witness_p%d" % p] = c["wstrb_hex"] if per[p] else "0x0000000000000000"
    if c["placement"] != "stream":
        n.update(rep_wall_s="2.0", src_placed_frac="1",
                 src_placed=str(c["window_bytes"]), imc_bracket="per_pass",
                 imc_passes=str(c["rounds"]))
    return n


def row_of(c, n):
    return {"issued_ops": str(P.expected_ops(c)),
            "completed_ops": str(P.expected_ops(c)),
            "notes": ";".join("%s=%s" % kv for kv in n.items())}


def test_bw_reducer_passes_a_clean_row():
    for prof, mask, ports in (("p2", "lo8", 2), ("p2", "full64", 1),
                              ("hb_hdm_m", "lo32", 2)):
        c = bw_cell(prof, mask, ports)
        r = R.reduce_bw(c, row_of(c, good_notes(c)), 0, True, None, "x")
        assert r["valid"] == 1, r["gate_mask"]
        assert r["completed_p1"] + r["completed_p0"] == P.expected_ops(c)


def test_bw_reducer_refuses_one_port_falling_back_to_full_line():
    c = bw_cell("p2", "lo8", 2)
    n = good_notes(c)
    # port 0 carried full-line beats; the SUM would still equal... nothing:
    # the per-port check is what catches it
    n["pw_pbeats_p1"] = str(P.expected_ops(c))
    n["pw_pbeats_p0"] = "0"
    r = R.reduce_bw(c, row_of(c, n), 0, True, None, "x")
    assert "G_MASK_BEATS" in r["gate_mask"] and r["valid"] == 0


def test_bw_reducer_refuses_a_wrong_witness_and_a_leaked_mask():
    c = bw_cell("p2", "lo8", 2)
    n = good_notes(c)
    n["pw_witness_p0"] = "0x00000000ffffffff"
    assert "G_MASK_WITNESS" in R.reduce_bw(c, row_of(c, n), 0, True, None,
                                           "x")["gate_mask"]
    c = bw_cell("p2", "full64", 2)
    n = good_notes(c)
    n["pw_pbeats_p0"] = "5"            # a full64 control with partial beats
    assert "G_MASK_BEATS" in R.reduce_bw(c, row_of(c, n), 0, True, None,
                                         "x")["gate_mask"]


def test_bw_reducer_refuses_a_port_count_mismatch():
    c = bw_cell("p2", "lo8", 2)
    n = good_notes(c)
    n["bstat_p0_b_fire"] = str(int(n["bstat_p0_b_fire"]) - 1)
    assert "G_PORTFIRE" in R.reduce_bw(c, row_of(c, n), 0, True, None,
                                       "x")["gate_mask"]


def test_bw_reducer_refuses_an_hdm_row_without_target_hdm():
    c = bw_cell("hb_hdm_m", "lo8", 2)
    n = good_notes(c)
    n["target_hdm"] = "0"
    assert "G_PA" in R.reduce_bw(c, row_of(c, n), 0, True, None,
                                 "x")["gate_mask"]


def test_bw_reducer_never_fills_drain_with_setup_time():
    c = bw_cell("hb_hdm_m", "lo8", 2)
    n = good_notes(c)
    n["rep_setup_s"] = "0.7"
    r = R.reduce_bw(c, row_of(c, n), 0, True, None, "x")
    assert r["drain_s"] == "NA"


def lat_cell(mask="lo8", topo="ls_ls_m", mode="plain"):
    c = [x for x in P.cells("lat", 1) if x["topology_id"] == topo
         and x["mask_id"] == mask and x["timing_mode"] == mode][0]
    return P.complete_cell(c, HDM)


def write_lat(tmp_path, c, n, status="ok", cycles=200):
    d = tmp_path / c["case_id"]
    d.mkdir()
    with (d / "latencies.csv").open("w") as f:
        w = csv.writer(f)
        w.writerow("case,home,start_node,start_state,op_node,op,test_idx,"
                   "line_idx,pa,cpu,timing_source,latency_ticks,latency_ns,"
                   "value_observed,status,hot_ns".split(","))
        for i in range(n):
            w.writerow(["x", "S1", "S1", "M", "CXL", "W", i // 64, i % 64,
                        "0x0", -1, "fpga", cycles + i % 7,
                        int((cycles + i % 7) * 2.5), "0x0", status, 0])
    tgt = 1 if c["target_kind"] == "hdm" else 0
    # The layout the actor really writes: result.rpt, not report.txt; the
    # PLAN lines exist only on --dry-run (the 2026-09-11 pilot's first cell).
    (d / "result.rpt").write_text(
        "device hints: rd=1 wr=2; op timing=fpga_cycles; target_hdm=%d; "
        "dev_timing=per-op(W=%s)\n"
        "device op control: dev_ctrl_cpu=%d dev_batch=off (x)\n"
        "device write strobe: mask_id=%s wstrb=%s write_bytes=%d "
        "op_expected=x timing_mode=%s\n"
        % (tgt, c["timing_mode"], P.CTRL_CPU, c["mask_id"], c["wstrb_hex"],
           c["write_bytes"], c["timing_mode"]))
    return d


def lat_stdout(c, n):
    return "CASE case=x samples=%d median_ns=1 status=OK\n" % n


def test_lat_reducer_refuses_a_batched_run(tmp_path):
    c = lat_cell()
    n = P.LAT_TESTS * P.LAT_ITERS
    d = write_lat(tmp_path, c, n)
    rpt = (d / "result.rpt").read_text().replace(
        "dev_timing=per-op(W=plain)", "dev_timing=batched(serialized,scan; W=plain)")
    (d / "result.rpt").write_text(rpt)
    pb = P.expected_lat_pbeats(c)
    r = R.reduce_lat(c, d, 0, True, lat_stdout(c, n), probe(0, 0),
                     probe(pb, 0, c["wstrb_hex"]), "x")
    assert "G_FRAME" in r["gate_mask"]


def probe(pb1, pb0, wit1="0x0000000000000000"):
    return {"pbeats": {1: pb1, 0: pb0}, "witness": {1: wit1, 0: "0x0"},
            "wstrb": {1: "0xffffffffffffffff", 0: "0xffffffffffffffff"},
            "ok": True}


def test_lat_reducer_counts_real_samples_and_real_beats(tmp_path):
    c = lat_cell()
    n = P.LAT_TESTS * P.LAT_ITERS
    d = write_lat(tmp_path, c, n)
    pb = P.expected_lat_pbeats(c)
    r = R.reduce_lat(c, d, 0, True, lat_stdout(c, n), probe(100, 7),
                     probe(100 + pb, 7, c["wstrb_hex"]), "x")
    assert r["valid"] == 1, r["gate_mask"]
    assert r["actual_samples"] == n
    assert r["lat_p99_ns"] >= r["lat_p95_ns"] >= r["lat_p50_ns"] > 0


def test_lat_reducer_refuses_a_short_run(tmp_path):
    # the 09-10 reducer wrote the PLANNED count into issued/completed
    c = lat_cell()
    n = P.LAT_TESTS * P.LAT_ITERS - 64
    d = write_lat(tmp_path, c, n)
    pb = P.expected_lat_pbeats(c)
    r = R.reduce_lat(c, d, 0, True, lat_stdout(c, n), probe(0, 0),
                     probe(pb, 0, c["wstrb_hex"]), "x")
    assert "G_SAMPLES" in r["gate_mask"]
    assert r["completed_ops"] == n


def test_lat_reducer_refuses_missing_partial_beats(tmp_path):
    c = lat_cell()
    n = P.LAT_TESTS * P.LAT_ITERS
    d = write_lat(tmp_path, c, n)
    r = R.reduce_lat(c, d, 0, True, lat_stdout(c, n), probe(0, 0),
                     probe(0, 0), "x")
    assert "G_MASK_BEATS" in r["gate_mask"]


def test_lat_reducer_refuses_hdm_without_target_bit(tmp_path):
    c = lat_cell(topo="hdm_rs_m")
    n = P.LAT_TESTS * P.LAT_ITERS
    d = write_lat(tmp_path, c, n)
    rpt = (d / "result.rpt").read_text().replace("target_hdm=1;", "target_hdm=0;")
    (d / "result.rpt").write_text(rpt)
    pb = P.expected_lat_pbeats(c)
    r = R.reduce_lat(c, d, 0, True, lat_stdout(c, n), probe(0, 0),
                     probe(pb, 0, c["wstrb_hex"]), "x")
    assert "G_TARGET" in r["gate_mask"]


def test_summary_keeps_p99_and_marks_incomplete_groups():
    rows = []
    c = lat_cell()
    for rep, valid in ((1, 1), (2, 1), (3, 0)):
        rows.append(dict({k: "" for k in P.FIELDS}, **{
            k: c[k] for k in P.GROUP}, rep=rep, valid=valid,
            lat_p50_ns=100 + rep, lat_p95_ns=150, lat_p99_ns=200 + rep,
            op_expected=c["op_expected"], write_bytes=c["write_bytes"]))
    s = R.summarize(rows)
    assert len(s) == 1
    g = s[0]
    assert g["valid_reps"] == 2 and g["status"] == "incomplete"
    assert g["lat_p99_ns_median"] == pytest.approx(201.5)


def smoke_out(c, ok=True, mism=0):
    lines = []
    for p in (1, 0):
        active = (p == 1 and c["port_mode"] in ("p1", "both", "both_xmask")) \
            or (p == 0 and c["port_mode"] in ("p0", "both", "both_xmask"))
        lines.append("PWB_PORT port=%d active=%d mask=0x0 pattern=0x0 lines=%d "
                     "status=success resp=%d aw_fire=%d w_fire=%d b_fire=%d "
                     "pbeats_delta=0 expect_pbeats=0 witness=0x0 "
                     "expect_witness=0x0 ok=%d"
                     % (p, int(active), 8 if active else 0, 8 if active else 0,
                        8 if active else 0, 8 if active else 0,
                        8 if active else 0, int(ok)))
    lines.append("PWB_RESULT target=dram node=1 target_hdm=0 hint=nc port=p1 "
                 "holder_cpu=36 bytes_checked=1152 mismatches=%d "
                 "sentinel_lines=10 sentinel_mismatches=0 port_gates=%s "
                 "verdict=%s" % (mism, "PASS" if ok else "FAIL",
                                 "PASS" if ok and not mism else "FAIL"))
    return "\n".join(lines)


def test_smoke_reducer_needs_the_bytes_and_every_port():
    c = [P.complete_cell(x, HDM) for x in P.cells("smoke", 1)
         if x["topology_id"] == "ls_ls_m" and x["port_mode"] == "p1"][0]
    assert R.reduce_smoke(c, smoke_out(c), 0, True, "x")["valid"] == 1
    assert "G_BYTES" in R.reduce_smoke(c, smoke_out(c, mism=3), 1, True,
                                       "x")["gate_mask"]
    assert "G_PORTS" in R.reduce_smoke(c, smoke_out(c, ok=False), 1, True,
                                       "x")["gate_mask"]
    # no output at all is a failure, never a pass with zero bytes checked
    assert R.reduce_smoke(c, "", 0, True, "x")["valid"] == 0


def test_flits_per_op_cancels_the_active_frame():
    import analyze_partial_write as A
    f = A._f_link()
    assert f == pytest.approx(32e9 * 16 * (128 / 130) / (68 * 8))
    r = {"link_util_rx": "0.5", "achieved_mops": "400"}
    assert A.flits_per_op(r, "link_util_rx") == pytest.approx(0.5 * f / 400e6)
    # a row without a link counter (every non-stream row) has no flit count
    for bad in ("NA", "nan", ""):
        assert A.flits_per_op({"link_util_rx": bad, "achieved_mops": "400"},
                              "link_util_rx") is None
    assert A.flits_per_op({"link_util_rx": "0.5", "achieved_mops": "0"},
                          "link_util_rx") is None
