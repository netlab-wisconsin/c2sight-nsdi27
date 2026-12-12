"""The HDM host-bias saturation matrix, its command lines and its gates.

No root, no FPGA, no rig -- everything here is `make check`. What it pins:

  * the FROZEN summary schema (ds §7). Column names and ORDER are a contract:
    the figure, the reducer and the results doc all index into it.
  * the command line each cell produces. A `--repeat-with-setup` cell that
    silently lost its `--window-bytes`, or an HDM cell that lost the PA-proof
    gate, would still RUN -- and would measure a different corner under this
    one's name.
  * the run ORDER. Twins adjacent, alternating which home leads, fixed seed.
  * the gate arithmetic, on synthetic notes dicts, including the two cases
    that must FAIL: a short placement and a device row whose derived HDM bit
    disagrees with the home it claims.
"""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))), "python"))

from experiments.hdm_host_bias_saturation import hb_plan as P
from experiments.hdm_host_bias_saturation import reduce_hb_saturation as R


# ---- the frozen schema ---------------------------------------------------- #

def test_summary_schema_is_the_ds_one():
    """ds §7, verbatim. If this changes, the ds changes first."""
    assert P.SUMMARY_COLUMNS == (
        "schema_version,case_id,rep,actor,home,bias,holder_socket,"
        "holder_state,hint,reader_cpus,holder_cpus,threads,ports,window_bytes,"
        "stripe_bytes,rounds,offered_mops,unpaced,issued_ops,completed_ops,"
        "active_seconds,wall_seconds,active_bw_gb_s,wall_bw_gb_s,duty,"
        "placed_bytes,port0_ar_stall,port1_ar_stall,rc,mismatches,gate_mask,"
        "valid,source_csv,source_log").split(",")


def test_zero_is_unpaced_not_a_rung():
    """0 in the rate ladder is UNPACED. A figure that plotted it at x = 0
    would draw an offered load of nothing and a full-rate achieved value."""
    assert P.RATE_LADDER[-1] == 0
    assert all(r > 0 for r in P.RATE_LADDER[:-1])
    assert list(P.RATE_LADDER[:-1]) == sorted(P.RATE_LADDER[:-1])


# ---- the construction ----------------------------------------------------- #

def test_holders_readers_and_conductor_are_disjoint():
    """A conductor parked on a holder's core, or a reader sharing an SMT
    sibling with one, silently stops the corner being what it claims."""
    hold = set(P.HOLDERS["RS"]) | set(P.HOLDERS["LS"])
    read = set(P.READERS)
    assert not hold & read
    assert P.CONDUCTOR not in hold and P.CONDUCTOR not in read
    # This box: socket 0 = 0-31, socket 1 = 32-63, SMT siblings +64.
    assert all(c < 32 for c in P.HOLDERS["RS"])
    assert all(32 <= c < 64 for c in P.HOLDERS["LS"])
    assert all(32 <= c < 64 for c in P.READERS)


def test_stripe_is_one_mib_and_fits_the_l2():
    c = P.cell("device", "HDM", "RS", "M")
    assert P.stripe_bytes(c) == 1 << 20          # 8 MiB over 8 holders
    assert P.stripe_bytes(c) < (2 << 20)         # under one core's 2 MiB L2
    assert P.stripe_bytes(P.cell("device", "HDM", "RS", "I")) == 0


def test_setup_strings():
    assert (P.setup_string(P.cell("device", "HDM", "RS", "M"))
            == "host_dirty_split:8:0,1,2,3,4,5,6,7")
    assert (P.setup_string(P.cell("device", "HDM", "LS", "E"))
            == "host_clean_split:8:32,33,34,35,36,37,38,39")
    # cold_hdm, not cold: the DEVICE cache has to be purged too, or an
    # allocating hint is served from the previous round's copy and the I
    # corner is silently a DCOH-hit corner.
    assert P.setup_string(P.cell("device", "HDM", "RS", "I")) == "cold_hdm"
    assert P.setup_string(P.cell("device", "DRAM", "RS", "I")) == "cold"


# ---- the command lines ---------------------------------------------------- #

def test_device_hdm_cell_carries_the_pa_gate_and_the_window():
    c = P.cell("device", "HDM", "RS", "M", ports=2, offered_mops=400)
    cmd = P.build_cmd(c, "out.csv", "0000:bd:00.1")
    assert "--allow-device-hdm" in cmd
    assert cmd[cmd.index("--target") + 1] == "hdm"
    assert cmd[cmd.index("--ports") + 1] == "2"
    assert cmd[cmd.index("--rate-mops") + 1] == "400"
    assert cmd[cmd.index("--window-bytes") + 1] == str(P.WINDOW_BYTES)
    assert cmd[cmd.index("--repeat-with-setup") + 1] == str(P.ROUNDS)
    # Never on a read campaign, at any point, for any reason (ds §9).
    assert "--device-bias" not in cmd
    assert "--allow-hdm-db-nc-risk" not in cmd
    assert cmd[cmd.index("--dir") + 1] == "rd"


def test_host_cell_takes_no_device_gate_and_pins_its_cores():
    c = P.cell("host", "HDM", "RS", "M", threads=4)
    cmd = P.build_cmd(c, "out.csv", "B")
    assert "--allow-device-hdm" not in cmd     # a host actor derives no bit
    assert "--hint" not in cmd                 # nor does it carry one
    assert cmd[cmd.index("--cpus") + 1] == "48,49,50,51"
    assert cmd[cmd.index("--threads") + 1] == "4"
    assert cmd[cmd.index("--conductor-cpu") + 1] == "31"


def test_unpaced_cells_omit_rate_mops():
    cmd = P.build_cmd(P.cell("device", "HDM", "RS", "M"), "o.csv", "B")
    assert "--rate-mops" not in cmd


def test_robust_cells_are_named_apart():
    """A robustness row and a headline row in one CSV must not collide: the
    ds forbids picking the headline configuration as the best of these."""
    head = P.case_id(P.cell("device", "HDM", "RS", "M"))
    for var in (P.cell("device", "HDM", "RS", "M", window=4 << 20),
                P.cell("device", "HDM", "RS", "M", nholders=4),
                P.cell("device", "HDM", "RS", "M", rounds=100)):
        assert P.case_id(var) != head
    assert all(P.case_id(c) != head for c in P.phase_robust()
               if c["actor"] == "device")
    # A smaller window really does shrink the walk AND the placement.
    c = P.cell("device", "HDM", "RS", "M", window=4 << 20)
    cmd = P.build_cmd(c, "o.csv", "B")
    assert cmd[cmd.index("--window-bytes") + 1] == str(4 << 20)
    assert P.stripe_bytes(c) == (512 << 10)
    # ... but the ALLOCATION stays MiB-scale so the PAs stay contiguous.
    assert cmd[cmd.index("--ws-bytes") + 1] == "8M"


def test_big_window_cell_allocates_for_it():
    c = P.cell("device", "HDM", "RS", "I", window=32 << 20)
    cmd = P.build_cmd(c, "o.csv", "B")
    assert cmd[cmd.index("--ws-bytes") + 1] == "32M"


# ---- the run order -------------------------------------------------------- #

def test_twins_run_adjacent_and_swap_lead():
    cells = P.phase_main()
    o1 = P.order_cells(cells, 1)
    o2 = P.order_cells(cells, 2)
    assert len(o1) == len(cells) and len(o2) == len(cells)
    # Each HDM/DRAM pair is adjacent, so whatever drifts over an hour drifts
    # across both members of the comparison equally.
    for order in (o1, o2):
        i = 0
        while i < len(order):
            k = P.twin_key(order[i])
            run = [order[i]]
            while i + len(run) < len(order) and P.twin_key(order[i + len(run)]) == k:
                run.append(order[i + len(run)])
            homes = [c["home"] for c in run]
            assert len(set(homes)) == len(homes), homes
            i += len(run)
    # ... and which home leads alternates with the rep.
    assert o1[0]["home"] != o2[0]["home"]
    assert P.order_cells(cells, 1) == o1        # deterministic


# ---- the gates ------------------------------------------------------------ #

def _row(**kw):
    r = {"rounds": P.ROUNDS, "rc": 0, "issued_ops": 100, "completed_ops": 100,
         "active_seconds": 1.0, "wall_seconds": 2.0}
    r.update(kw)
    return r


def _notes(**kw):
    n = {"target_hdm": "1", "d2h_bypass": "0", "err": "0",
         "src_placed": str(P.WINDOW_BYTES),
         "repeat_with_setup": str(P.ROUNDS)}
    n.update(kw)
    return n


def test_all_gates_pass_on_a_good_device_row():
    c = P.cell("device", "HDM", "RS", "M")
    mask, failed = R.gate_mask(_row(), _notes(), c)
    assert failed == []
    assert mask.split("+") == ["G_PA", "G_STATE", "G_PASS", "G_DONE", "G_TIMING"]


def test_short_placement_fails_g_state():
    """The corner is "8 MiB held by 8 cores". Half of it held is a KNOWN
    mixture with cold memory, and the row's name no longer describes it."""
    c = P.cell("device", "HDM", "RS", "M")
    _, failed = R.gate_mask(_row(), _notes(src_placed=str(4 << 20)), c)
    assert failed == ["G_STATE"]


def test_wrong_derived_hdm_bit_fails_g_pa():
    """A DRAM row that came back with target_hdm=1, or an HDM row with 0, is
    not a mislabelled measurement -- it is the bit that wedges the DCOH."""
    c = P.cell("device", "DRAM", "RS", "M")
    _, failed = R.gate_mask(_row(), _notes(target_hdm="1"), c)
    assert "G_PA" in failed
    c = P.cell("device", "HDM", "RS", "M")
    _, failed = R.gate_mask(_row(), _notes(target_hdm="0"), c)
    assert "G_PA" in failed


def test_device_bias_row_fails_g_pa():
    """This campaign is host bias only. A row whose resolved d2h_bypass is 1
    answers a different question and must never sit beside these."""
    c = P.cell("device", "HDM", "RS", "M")
    _, failed = R.gate_mask(_row(), _notes(d2h_bypass="1"), c)
    assert "G_PA" in failed


def test_incomplete_stream_fails_g_done():
    c = P.cell("device", "HDM", "RS", "M")
    _, failed = R.gate_mask(_row(issued_ops=100, completed_ops=99), _notes(), c)
    assert "G_DONE" in failed


def test_active_longer_than_wall_fails_g_timing():
    """Two different clocks -- the FPGA's 400 MHz counter and the host's
    CLOCK_MONOTONIC -- so this ordering is a real check, not a tautology."""
    c = P.cell("device", "HDM", "RS", "M")
    _, failed = R.gate_mask(_row(active_seconds=3.0, wall_seconds=2.0),
                            _notes(), c)
    assert "G_TIMING" in failed


def test_holderless_row_must_not_report_a_placement():
    c = P.cell("device", "HDM", "RS", "I")
    _, failed = R.gate_mask(_row(), _notes(src_placed=None) | {}, c)
    n = _notes()
    del n["src_placed"]
    _, failed = R.gate_mask(_row(), n, c)
    assert failed == []
    _, failed = R.gate_mask(_row(), _notes(), c)     # a holder that should
    assert "G_STATE" in failed                       # not be there


# ---- the ceiling verdict -------------------------------------------------- #

def _agg(rate, gbs, **kw):
    c = P.cell("device", "HDM", "RS", "M", ports=2, offered_mops=rate)
    c.update(kw)
    return {"case_id": P.case_id(c), "active_gb_s_med": gbs, "cell": c}


def test_a_plateau_is_a_ceiling_and_a_climb_is_not():
    flat = R.ceiling_verdict([_agg(100, 10.0), _agg(600, 19.8), _agg(796, 20.0)])
    assert set(v[0] for v in flat.values()) == {"CEILING"}
    climb = R.ceiling_verdict([_agg(100, 10.0), _agg(600, 16.0), _agg(796, 20.0)])
    verdict, val, why = list(climb.values())[0]
    assert verdict == "ACHIEVED_MAX"
    assert val == 20.0
    assert "not a plateau" in why


def test_one_rung_cannot_be_a_ceiling():
    one = R.ceiling_verdict([_agg(796, 20.0)])
    assert list(one.values())[0][0] == "UNRESOLVED"


# ---- the cold-pass control (ds §4.8, rev 2) -------------------------------- #

def test_cold_cells_are_named_and_built_apart():
    """A cold cell and a warm cell at the same reader count are different
    measurements and must never share a case_id."""
    cold = P.cell("host", "HDM", "RS", "I", threads=4, cold=1)
    warm = P.cell("host", "HDM", "RS", "M", threads=4)
    assert P.case_id(cold) != P.case_id(warm)
    assert P.case_id(cold) == "HB.HDM.I.COLD.t4"
    cmd = P.build_cmd(cold, "o.csv", "B")
    assert "--cold-pass" in cmd
    assert cmd[cmd.index("--setup") + 1] == "cold"
    # bw_run refuses these two together; asking for both would abort the cell.
    assert "--repeat-with-setup" not in cmd
    assert cmd[cmd.index("--duration-ms") + 1] == str(P.COLD_MS)


def test_cold_row_reads_the_cold_frames(tmp_path):
    """cold_read_s / cold_wall_s, not warm_read_s / rep_wall_s. Reading the
    warm keys off a cold row would give an empty active frame and a rate of
    NA on every point of the control."""
    c = P.cell("host", "HDM", "RS", "I", threads=4, cold=1)
    notes = {"cold_pass": "1", "cold_rounds": "40", "cold_read_s": "0.5",
             "cold_wall_s": "0.8", "err": "0"}
    log = tmp_path / "c.log"
    log.write_text("  ops             : completed=1310720 over 0.500000 s\n")
    res = {"cell": c, "rep": 1, "rc": 0, "notes": notes, "log": str(log),
           "elapsed_s": 1.0}
    r = R.row_of(res, notes)
    assert r["completed_ops"] == 1310720
    assert abs(r["active_bw_gb_s"] - 1310720 * 64 / 0.5 / 1e9) < 1e-9
    assert r["active_seconds"] == 0.5
    assert r["wall_seconds"] == 0.8
    assert r["rounds"] == 40
    assert r["holder_cpus"] == "NA"          # there is no holder
    assert r["_failed"] == []


def test_the_alignment_notch_is_sampled():
    """ds rev 2: the HDM notch is at 4, 8 and 16 readers, and the envelope is
    at 3, 5, 6, 7, 10, 12, 14. A ladder that missed either would report one of
    them as the curve."""
    lad = set(P.THREAD_LADDER)
    assert {4, 8, 16} <= lad
    assert {3, 5, 6, 7, 10, 12, 14} <= lad
    assert P.THREAD_LADDER == tuple(range(1, 17))
    # ... and the cold control walks the same ladder, or the two cannot be
    # compared point for point.
    cold_t = sorted(c["threads"] for c in P.phase_cold() if c["home"] == "HDM")
    assert cold_t == sorted(P.THREAD_LADDER)


# ---- the shard placement control (ds §4.8, rev 3) -------------------------- #

def test_shard_control_is_a_placement_pair_at_one_window():
    """The control's whole value is that the two cells differ in ONE thing.
    Round-robin sharding caps at one L2 whatever k is, so at the headline
    8 MiB window the shard cell would place a quarter and flush the rest --
    two working sets, not two placements."""
    cells = P.phase_shard()
    windows = {c["window"] for c in cells}
    assert windows == {2 << 20}
    shard = [c for c in cells if c["shard"]]
    split = [c for c in cells if not c["shard"]]
    assert len(shard) == len(split) == 4          # 2 homes x 2 port counts
    assert P.setup_string(shard[0]).startswith("host_dirty_shard:8:")
    assert P.setup_string(split[0]).startswith("host_dirty_split:8:")
    # Same holders, same k -- only the policy differs.
    assert (P.setup_string(shard[0]).split(":", 1)[1]
            == P.setup_string(split[0]).split(":", 1)[1])


def test_shard_and_split_have_different_case_ids():
    a = P.cell("device", "HDM", "RS", "M", shard=1, window=2 << 20)
    b = P.cell("device", "HDM", "RS", "M", window=2 << 20)
    assert P.case_id(a) != P.case_id(b)
    assert "shard" in P.case_id(a) and "shard" not in P.case_id(b)
    # ... and neither collides with the headline cell, whose rule the figure
    # draws.
    assert P.case_id(a) != P.case_id(P.cell("device", "HDM", "RS", "M"))
