"""The queue-chain census: the frozen tables, the chain arithmetic, and the
two-segment burst fit.

Design spec: doc/specs/2026-09-04-selfload-queue-chain-ds.zh.md sections 5.1,
5.2, 7.3 and 7.3b.

NO HARDWARE, NO ROOT.  Four things are pinned here and nowhere else:

  1. THE THREE FROZEN HEADERS.  qchain_summary.csv, qchain_pairs.csv and
     qchain_burst.csv are quoted column by column in the ds and read by the
     figure scripts.  A renamed or reordered column is invisible to a CSV
     reader and shifts every plot after it.

  2. THE NESTING RULE.  sum_visible() decides which queues are ADDED and which
     are already inside another one.  Adding a nested segment twice makes the
     gap this campaign exists to measure disappear; the ds's own gate can only
     catch the over-count, so the rule is checked here on all three of its
     cases.

  3. THE CLOCKS.  Two reducers that disagree about the uncore clock draw two
     different pictures of one machine, so the constants are asserted equal to
     the thread ladder's.

  4. THE BURST FIT.  knee_fit() is a hand-written least squares with a
     degenerate case at each end of the k list.  It is checked against a
     planted knee and against a line that has none.
"""
import csv
import importlib.util
import json
import os
import subprocess
import sys

import pytest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
REDUCER = os.path.join(REPO, "python", "experiments", "host_bw_lat",
                       "reduce_selfload_qchain.py")
RUNNER = os.path.join(REPO, "python", "experiments", "host_bw_lat",
                      "run_selfload_qchain.py")
LADDER = os.path.join(REPO, "python", "experiments", "host_bw_lat",
                      "reduce_selfload_ladder.py")


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


@pytest.fixture(scope="module")
def red():
    return _load(REDUCER, "reduce_selfload_qchain")


@pytest.fixture(scope="module")
def ladder():
    return _load(LADDER, "reduce_selfload_ladder")


@pytest.fixture(scope="module")
def runner():
    return _load(RUNNER, "run_selfload_qchain")


# ------------------------------------------------------------------ clocks

def test_clock_constants_match_the_thread_ladder(red, ladder):
    """ds section 5.1 gives one clock per box for BOTH campaigns.  The queue
    chain re-measures the ladder's own segments as its control (ds section 6
    item 1), so a different constant here would make the control fail for a
    reason that is not the machine."""
    assert red.U == ladder.U == 2.3
    assert red.DCLK == ladder.DCLK == 2.4
    assert red.LINE == ladder.LINE == 64.0
    assert red.STALL_MULT == ladder.STALL_MULT


def test_residency_is_occupancy_over_inserts_over_the_clock(red):
    # 230 000 ticks over 1 000 inserts at 2.3 GHz = 100 ns.
    assert red.residency(230000, 1000, red.U * 1e9) == pytest.approx(100.0)
    assert red.residency(2400, 10, red.DCLK * 1e9) == pytest.approx(100.0)
    # An absent column is NOT a zero: a queue nobody programmed measured
    # nothing, and a 0 ns segment on a bar chart is a claim.
    assert red.residency(None, 1000, red.U * 1e9) is None
    assert red.residency(230000, 0, red.U * 1e9) is None
    assert red.residency(230000, 1000, None) is None


def test_upi_clock_comes_from_the_windows_own_clockticks(red):
    """ds section 5.1 row U5 / gate G-clk: the link layer counts in its own
    kfclks, and the column is summed over the three link boxes."""
    ticks = 3 * 2.4e9 * 2.0            # three boxes, 2.4 GHz, a 2 s window
    assert red.upi_clock_hz(ticks, 2.0) == pytest.approx(2.4e9)
    # One box's rate, asked for explicitly.
    assert red.upi_clock_hz(2.4e9 * 2.0, 2.0, nbox=1) == pytest.approx(2.4e9)
    assert red.upi_clock_hz(None, 2.0) is None
    assert red.upi_clock_hz(1.0, 0.0) is None
    # and it feeds residency() straight, in Hz.
    assert red.residency(240, 1, red.upi_clock_hz(ticks, 2.0)) \
        == pytest.approx(100.0)


# ---------------------------------------------------------------- identity

def test_identity_is_the_two_window_difference_per_sample(red):
    assert red.identity(1200, 200, 1000) == pytest.approx(1.0)
    # A pair with no press_only twin passes 0: at N = 0 the raw count per
    # sample IS the probe's own, which is the only rung G-ident judges.
    assert red.identity(1000, 0, 1000) == pytest.approx(1.0)
    assert red.identity(None, 0, 1000) is None
    assert red.identity(1000, 0, 0) is None


def test_ident_ok_is_an_absolute_band(red):
    assert red.ident_ok(1.10, 1.0, 0.15) is True
    assert red.ident_ok(0.80, 1.0, 0.15) is False
    assert red.ident_ok(1.08, 1.0, 0.10) is True
    assert red.ident_ok(1.12, 1.0, 0.10) is False
    # "0 per line" is an expectation like any other.
    assert red.ident_ok(0.05, 0.0, 0.15) is True
    # A pair the ds records rather than judges has no verdict, and neither
    # does a pair nothing measured.  Neither is a failure.
    assert red.ident_ok(3.0, None, 0.15) is None
    assert red.ident_ok(None, 1.0, 0.15) is None


def test_ident_table_covers_every_pair_on_both_kernels(red):
    for p in red.PAIRS:
        for k in red.KERNELS:
            assert (p[0], k) in red.IDENT, (p[0], k)


def test_the_measured_pairs_have_no_expectation(red):
    """ds section 6 item 5 and item 8 make these MEASUREMENTS, so an identity
    that judged them would decide the answer in advance."""
    assert red.IDENT[("m2m_wr_posted", "nt")] is None
    assert red.IDENT[("m2m_wr_nonposted", "nt")] is None
    assert red.IDENT[("m3_rxc_adreq", "nt")] is None
    assert red.IDENT[("m3_rxc_blwb", "nt")] is None
    # ... and the ones the ds does state are stated.
    assert red.IDENT[("m3_rxc_adreq", "rd")] == 1.0
    assert red.IDENT[("m3_rxc_blwb", "rd")] == 0.0
    assert red.IDENT[("irq", "nt")] == 1.0
    assert red.IDENT[("class", "rd")] == 1.0
    # G-ident judges the CMS tile pairs on the CHA X difference only; the
    # source tile's egress is recorded (ds section 5.2, section 10 item 2).
    assert red.IDENT[("cms_rx_bl_x", "nt")] == 1.0
    assert red.IDENT[("cms_rx_bl_x", "rd")] == 0.0
    assert red.IDENT[("cms_tx_h_bl", "nt")] is None


# --------------------------------------------------------------- the chain

def _chain_row(**kw):
    r = {"core_ns": 50.0,
         "cms_tx_h_ad_res": 10.0, "cms_tx_v_ad_res": 5.0,
         "cms_rx_ad_res": 8.0,
         "cms_tx_h_bl_res": 10.0, "cms_tx_v_bl_res": 5.0,
         "cms_rx_bl_res": 8.0,
         "irq_res": 20.0, "class_res": 100.0,
         "m2m_rxc_ad_res": 30.0,
         "m2m_wr_posted_res": 40.0, "m2m_wr_nonposted_res": 7.0,
         "rrq_res": 500.0, "wbq_res": 600.0, "wpq_res_ns": 111.0,
         "m2m_home_tracker_res": 222.0,
         "m3_rxc_adreq_res": 11.0, "m3_rxc_blwb_res": 11.0,
         "m3_flq_ad_req_res": 12.0, "m3_flq_bl_wb_res": 12.0,
         "m3_flq_bl_ncb_res": 999.0,
         "upi_txl_res": 1.0, "upi_rxl_home_res": 2.0,
         "m3_cms_home_bl_res": 3.0, "m3_flq_ad_rsp_home_res": 4.0,
         "ident_fail": ""}
    r.update(kw)
    return r


# core + the two source-tile egress legs + the destination tile + IRQ + TOR
BASE = 50.0 + 10.0 + 5.0 + 8.0 + 20.0 + 100.0


def test_sum_visible_rd_adds_no_m2m_write_segment(red):
    """ds section 7.3: for `rd` the segment after the TOR is 0 -- the read's
    RPQ wait is already inside the TOR entry.  The M2M write columns are
    present in the row and must be ignored."""
    assert red.sum_visible(_chain_row(), "rd", "s1mem") == pytest.approx(BASE)


def test_sum_visible_nt_adds_rxc_and_the_larger_write_tracker(red):
    """ds section 7.3: m2m_rxc_ad + max(posted, non-posted).  WHICH tracker
    carries the write is the measurement (section 6 item 5), so the rule takes
    the larger rather than assuming one of them."""
    got = red.sum_visible(_chain_row(), "nt", "s1mem")
    assert got == pytest.approx(BASE + 30.0 + 40.0)
    # Swap them and the answer must not move: it is a max, not "posted".
    got = red.sum_visible(_chain_row(m2m_wr_posted_res=7.0,
                                     m2m_wr_nonposted_res=40.0),
                          "nt", "s1mem")
    assert got == pytest.approx(BASE + 30.0 + 40.0)


def test_sum_visible_p4_leaves_the_home_side_inside_the_tor(red):
    """ds section 7.3: on Path 4 the home RRQ / WBQ / M2M / WPQ all live
    INSIDE the requester's TOR entry, so adding them counts the same
    nanoseconds twice.  What IS added is the link chain and the return leg."""
    got = red.sum_visible(_chain_row(), "nt", "s0mem")
    assert got == pytest.approx(BASE + 11.0 + 12.0 + 1.0 + 2.0 + 3.0 + 4.0)
    # The NCB flow queue is "record only" (ds section 5.1 row U4).
    assert 999.0 not in (got,)
    got_rd = red.sum_visible(_chain_row(), "rd", "s0mem")
    assert got_rd == pytest.approx(BASE + 11.0 + 12.0 + 1.0 + 2.0 + 3.0 + 4.0)


def test_sum_visible_skips_a_pair_that_failed_its_identity(red):
    """ds section 11 item 4: drop the pair, keep running, do not tune the
    encoding until it passes."""
    got = red.sum_visible(_chain_row(ident_fail="class;m2m_wr_posted"),
                          "nt", "s1mem")
    assert got == pytest.approx(BASE - 100.0 + 30.0 + 7.0)


def test_sum_visible_is_none_when_nothing_was_measured(red):
    assert red.sum_visible({"ident_fail": ""}, "rd", "s1mem") is None


# ------------------------------------------------------------ the slot maps

def _get(red, pair, row):
    return red.PAIR_BY_NAME[pair][4](row)


def test_m2m_two_channel_sets_read_occupancy_from_slots_0_and_2(red):
    """ds part 2 Task 4 step 1 programs the tracker sets as
    {OCC.CH0, INS.CH0, OCC.CH1, INS.CH1}: the channels interleave, the event
    kinds do NOT.  Reading them as {occ, occ, ins, ins} inverts the ratio and
    still produces a plausible number, which is why it is pinned here."""
    row = {"m2m_set": "tracker", "m2m_s0": "700", "m2m_s1": "3",
           "m2m_s2": "460", "m2m_s3": "7"}
    occ, ins, hz = _get(red, "m2m_tracker", row)
    assert (occ, ins) == (1160.0, 10.0)
    assert hz == red.U * 1e9
    assert red.residency(occ, ins, hz) == pytest.approx(1160 / 10 / 2.3)
    for name, st in (("m2m_wr_posted", "wr_posted"),
                     ("m2m_wr_nonposted", "wr_nonposted")):
        occ, ins, _ = _get(red, name, dict(row, m2m_set=st))
        assert (occ, ins) == (1160.0, 10.0)


def test_m2m_rxc_set_is_a_pair_then_two_cycle_counters(red):
    """{RxC_AD_OCCUPANCY, RxC_AD_INSERTS, WPQ_NO_REG_CRD.CHN0, .CHN1}: only
    slots 0/1 are a queue; 2 and 3 are stall CYCLES and must never be summed
    into the inserts."""
    row = {"m2m_set": "rxc_wpqcrd", "m2m_s0": "460", "m2m_s1": "1",
           "m2m_s2": "1e9", "m2m_s3": "1e9"}
    occ, ins, hz = _get(red, "m2m_rxc_ad", row)
    assert (occ, ins) == (460.0, 1.0)
    assert red.residency(occ, ins, hz) == pytest.approx(200.0)


def test_m3_rxc_pairs_are_adjacent_one_class_each(red):
    """{OCC.AD_REQ, INS.AD_REQ, OCC.BL_WB, INS.BL_WB} (ds part 2 Task 4
    step 2) -- so the request class is slots 0/1 and the write class 2/3."""
    row = {"upi_set": "m3_rxc", "upi_r0": "230", "upi_r1": "1",
           "upi_r2": "690", "upi_r3": "2"}
    assert _get(red, "m3_rxc_adreq", row)[:2] == (230.0, 1.0)
    assert _get(red, "m3_rxc_blwb", row)[:2] == (690.0, 2.0)


def test_upi_link_layer_uses_its_own_clockticks_from_slot_2(red):
    """The upi_ll handles are {occupancy, inserts, CLOCKTICKS} on BOTH sockets
    (ds part 2 Task 4 step 2, ds section 5.1 row U5).  The link is not on the
    uncore clock, so a residency built with U would be wrong by the clock
    ratio and would still look like nanoseconds."""
    row = {"upi_set": "upi_ll", "window_s": "2.0",
           "upi_r0": "240", "upi_r1": "1", "upi_r2": str(3 * 2.4e9 * 2.0),
           "upi_h0": "480", "upi_h1": "1", "upi_h2": str(3 * 2.4e9 * 2.0)}
    occ, ins, hz = _get(red, "upi_txl", row)
    assert (occ, ins) == (240.0, 1.0)
    assert hz == pytest.approx(2.4e9)          # NOT red.U * 1e9
    assert red.residency(occ, ins, hz) == pytest.approx(100.0)
    occ, ins, hz = _get(red, "upi_rxl_home", row)
    assert red.residency(occ, ins, hz) == pytest.approx(200.0)


def test_flow_queue_and_home_cms_pairs_take_slots_0_and_1(red):
    """One FlowQ pair per handle (ds section 9 danger 15), and the home-side
    CMS set leads with its BL pair."""
    row = {"upi_set": "m3_flq_ad", "upi_r0": "230", "upi_r1": "1",
           "upi_h0": "460", "upi_h1": "1"}
    assert _get(red, "m3_flq_ad_req", row)[:2] == (230.0, 1.0)
    assert _get(red, "m3_flq_ad_rsp_home", row)[:2] == (460.0, 1.0)
    row = {"upi_set": "m3_cms_home", "upi_h0": "230", "upi_h1": "1",
           "upi_h2": "999", "upi_h3": "999"}
    assert _get(red, "m3_cms_home_bl", row)[:2] == (230.0, 1.0)


def test_the_store_vcore_set_has_no_residency_only_a_count(red):
    """Golden Cove has no outstanding event for streaming stores (ds section
    5.1 row 1'), so slot 0 is ALL_REQUESTS -- a COUNT.  Dividing it by slot 1
    (FB_FULL cycles) would be a number with no meaning."""
    row = {"vcore_set": "store", "vcore_khz": "2000000",
           "vcore_offc_occ": "1000", "vcore_offc_ins": "500"}
    occ, ins, hz = _get(red, "vcore", row)
    assert occ is None and ins == 1000.0
    assert red.residency(occ, ins, hz) is None
    row = {"vcore_set": "offcore", "vcore_khz": "2000000",
           "vcore_offc_occ": "400000", "vcore_offc_ins": "1000"}
    occ, ins, hz = _get(red, "vcore", row)
    assert (occ, ins) == (400000.0, 1000.0)
    assert hz == pytest.approx(2.0e9)
    assert red.residency(occ, ins, hz) == pytest.approx(200.0)


# ------------------------------------------------------------- the burst fit

KS = [1, 2, 4, 8, 12, 16, 20, 24, 32, 48, 64]


def test_knee_fit_recovers_a_planted_knee_and_both_slopes(red):
    """Below K the burst costs k single-line issues; above K it advances at
    the write-combining buffer recycle rate (ds section 3 item 4)."""
    ys = [50.0 + 5.0 * min(k, 16) + 20.0 * max(0, k - 16) for k in KS]
    fit = red.knee_fit(KS, ys)
    assert fit["knee"] == 16.0
    assert fit["slope_below"] == pytest.approx(5.0)
    assert fit["slope_above"] == pytest.approx(20.0)
    assert fit["sse"] == pytest.approx(0.0, abs=1e-6)
    assert fit["knee_open"] == 0
    # wc_pull_ns = the recycle slope times the buffer count.
    assert fit["pull_ns"] == pytest.approx(320.0)


def test_knee_fit_reports_a_straight_line_as_knee_open(red):
    """A line with no knee means the k list did not bracket the structure
    (ds section 5.2 G-burst, section 11 item 7): the fit lands on an end of
    the list and the caller must leave wc_* empty."""
    ys = [50.0 + 5.0 * k for k in KS]
    fit = red.knee_fit(KS, ys)
    assert fit["knee_open"] == 1
    assert fit["knee"] in (float(KS[0]), float(KS[-1]))


def test_knee_fit_reports_a_knee_at_the_top_of_the_list_as_open(red):
    ys = [50.0 + 5.0 * min(k, 48) + 40.0 * max(0, k - 48) for k in KS]
    fit = red.knee_fit(KS, ys)
    assert fit["knee"] == 48.0 or fit["knee_open"] == 1


def test_knee_fit_needs_three_points(red):
    assert red.knee_fit([1, 2], [1.0, 2.0]) is None
    assert red.knee_fit(KS, [None] * len(KS)) is None


def test_knee_fit_tolerates_noise(red):
    ys = [50.0 + 5.0 * min(k, 16) + 20.0 * max(0, k - 16) for k in KS]
    ys[3] += 1.0
    ys[7] -= 1.0
    fit = red.knee_fit(KS, ys)
    assert fit["knee"] == 16.0
    assert fit["slope_above"] == pytest.approx(20.0, abs=0.2)


# ------------------------------------------------------- a synthetic campaign

# Only the columns this reducer reads; the probe's full schema 10 is pinned by
# the probe's own test.
HDR = ["schema_version", "rep", "valid", "notes", "ladder_mode",
       "press_threads_active", "window_s",
       "achieved_total_gib_s", "achieved_bw_gib_s", "probe_gib_s",
       "lat_p25_ns", "lat_p50_ns", "lat_p75_ns", "lat_p95_ns",
       "pressure_completed_bytes", "probe_lines", "hist_samples", "probe_op",
       "pressure_dir",
       "cha_group", "tor_inserts", "tor_occupancy", "cha_ev2", "cha_ev3",
       "tor_inserts_home", "tor_occupancy_home",
       "x_s0_co", "x_s1_co", "x_s0_po", "x_s1_po", "po_press_lines",
       "cms_tile_x_s0", "cms_tile_x_s1",
       "rpq_inserts", "rpq_occupancy", "wpq_inserts", "wpq_occupancy",
       "imc_cas_rd", "imc_cas_wr", "m2m_dir_lookup", "m2m_dir_update",
       "m2m_set", "m2m_s0", "m2m_s1", "m2m_s2", "m2m_s3",
       "upi_set", "upi_r0", "upi_r1", "upi_r2", "upi_r3",
       "upi_h0", "upi_h1", "upi_h2", "upi_h3",
       "vcore_set", "vcore_khz", "vcore_clk", "vcore_offc_occ",
       "vcore_offc_ins", "vcore_l1d_pend",
       "press_set", "press_ncpu", "press_c0", "press_c1", "press_c2",
       "press_c3", "press_po_c0", "press_po_c1", "press_po_c2", "press_po_c3",
       "burst_k", "burst_count"]

# One rung's delivered lines: the probe's 1 000 plus 1 000 per pressure thread.
def _ops(n):
    return 1000 * (n + 1)


def _row(n, rep, group, m2m_set, **kw):
    """A census cell.  Every socket-summed pair inserts ONCE per delivered
    line, so every identity reads 1.0 at both rungs and the residencies stay
    put: 230 ticks per line at 2.3 GHz is 100 ns."""
    ops = _ops(n)
    r = {k: "" for k in HDR}
    r.update({"schema_version": "10", "rep": str(rep), "valid": "1",
              "ladder_mode": "threads", "press_threads_active": str(n),
              "window_s": "2.0", "probe_op": "nt",
              "achieved_total_gib_s": "%.4f" % (10.0 * n + 1.0),
              "achieved_bw_gib_s": "%.4f" % (10.0 * n),
              "probe_gib_s": "1.0",
              "lat_p25_ns": "%d" % (300 + 100 * n),
              "lat_p50_ns": "%d" % (400 + 100 * n),
              "lat_p75_ns": "%d" % (500 + 100 * n),
              "lat_p95_ns": "%d" % (900 + 100 * n),
              "pressure_completed_bytes": str(1000 * n * 64),
              "probe_lines": "1000", "hist_samples": "1000",
              "po_press_lines": str(1000 * n) if n else "0",
              "cha_group": group,
              "tor_inserts": str(ops), "tor_occupancy": str(230 * ops),
              "cha_ev2": "0", "cha_ev3": "0",
              # THE iMC HANDLE PROGRAMS ONE DIRECTION'S OCCUPANCY, NOT BOTH.
              # bw_imc_queue_open() (read) takes RPQ_INSERTS + RPQ_OCCUPANCY
              # + WPQ_INSERTS and bw_imc_queue_open_wr() (write) takes
              # RPQ_INSERTS + WPQ_INSERTS + WPQ_OCCUPANCY -- the box has four
              # counters and the header says so.  So the OTHER direction's
              # occupancy is a literal 0 with a NON-ZERO inserts beside it,
              # and a reducer that divides gets 0.0 ns for a queue nobody
              # programmed.  This tree is an `nt` run, so wpq is the real pair
              # and rpq_occupancy is the zero.
              "pressure_dir": "wr",
              "rpq_inserts": str(ops), "rpq_occupancy": "0",
              "wpq_inserts": str(ops), "wpq_occupancy": str(240 * ops),
              "imc_cas_rd": str(ops), "imc_cas_wr": "0",
              "m2m_set": m2m_set,
              "x_s0_co": str(230 * ops), "x_s1_co": str(ops),
              "x_s0_po": "0", "x_s1_po": "0"})
    if m2m_set == "tracker":
        # {OCC.CH0, INS.CH0, OCC.CH1, INS.CH1}: 230 occupancy ticks and one
        # insert per delivered line, split unevenly across the two channels.
        r.update({"m2m_s0": str(100 * ops), "m2m_s1": str(ops // 2),
                  "m2m_s2": str(130 * ops), "m2m_s3": str(ops - ops // 2)})
    elif m2m_set == "rxc_wpqcrd":
        # slots 0/1 are the AD ingress pair; 2/3 are WPQ-credit STALL CYCLES.
        r.update({"m2m_s0": str(460 * ops), "m2m_s1": str(ops),
                  "m2m_s2": "1000000", "m2m_s3": "1000000"})
    r.update(kw)
    return r


def _write_run(root, kernel, arm, stamp, group, rows, man=None):
    d = os.path.join(root, "log", "host_bw_lat",
                     f"qchain_{kernel}_{arm}_{stamp}_{group}")
    os.makedirs(os.path.join(d, "raw_datadir"), exist_ok=True)
    with open(os.path.join(d, "result.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=HDR)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    with open(os.path.join(d, "manifest.json"), "w") as fh:
        json.dump(man or {"probe_cha": 9, "probe_cha_home": 9, "family_m": 19,
                          "cha_active_s1": 32,
                          "threads_ladder": "0,4",
                          "chain_points": "parked,top"}, fh)
    return d


def _write_burst(root, arm, stamp, rows):
    d = os.path.join(root, "log", "host_bw_lat",
                     f"qchain_burst_nt_{arm}_{stamp}")
    os.makedirs(os.path.join(d, "raw_datadir"), exist_ok=True)
    with open(os.path.join(d, "result.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=HDR)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    with open(os.path.join(d, "manifest.json"), "w") as fh:
        json.dump({"burst_k_list": ",".join(str(k) for k in KS)}, fh)
    return d


def _burst_row(n, rep, k, p50):
    r = {k2: "" for k2 in HDR}
    r.update({"schema_version": "10", "rep": str(rep), "valid": "1",
              "ladder_mode": "threads", "press_threads_active": str(n),
              "window_s": "1.0", "probe_op": "nt_burst",
              "burst_k": str(k), "burst_count": "100",
              "lat_p25_ns": "%.1f" % (p50 * 0.9),
              "lat_p50_ns": "%.1f" % p50,
              "lat_p75_ns": "%.1f" % (p50 * 1.1),
              "lat_p95_ns": "%.1f" % (p50 * 1.5),
              "probe_lines": str(100 * k), "hist_samples": "100",
              "pressure_completed_bytes": str(1000 * n * 64),
              "vcore_set": "store", "vcore_khz": "2000000",
              "vcore_offc_occ": str(100 * k), "vcore_clk": "1000000"})
    return r


def _write_hist(d, stem, counts, over):
    import array
    a = array.array("I", list(counts) + [over])
    with open(os.path.join(d, "raw_datadir", f"{stem}.co_run.hist.u32"),
              "wb") as fh:
        a.tofile(fh)
    with open(os.path.join(d, "raw_datadir", "index.txt"), "a") as fh:
        fh.write(f"V seq=0 name={stem}.co_run.hist n={len(a)} width=4 "
                 f"min=0 max=1 label=fmt=hist1ns_trimmed_last_is_overflow\n")


@pytest.fixture()
def tree(tmp_path, red):
    """Three census runs and one burst run, two rungs, two repetitions.

    The census runs are the ds section 4.2 run list's numbers 1, 2 and 3 for
    the `nt` kernel on Path 2, so `tracker` appears TWICE and is reproduced
    rather than blended -- with a deliberate 4 % disagreement between the two
    so the `spread` column has something to say."""
    root = str(tmp_path)
    stamp = "T"
    core = {"vcore_set": "store", "vcore_khz": "2000000",
            "vcore_clk": "2000", "vcore_offc_occ": "1000",
            "vcore_offc_ins": "500", "vcore_l1d_pend": "400",
            "press_set": "store"}

    def press(n):
        if not n:
            return {}
        return {"press_ncpu": str(n), "press_c0": str(1000 * n),
                "press_c1": "500", "press_c2": "2000", "press_c3": "400",
                "press_po_c0": "0"}

    occ = _write_run(root, "nt", "s1mem", stamp, "occ",
                     [_row(n, rep, "occ", "rxc_wpqcrd", **dict(core,
                                                               **press(n)))
                      for n in (0, 4) for rep in (1, 2)])
    for n, rep, stem in ((0, 1, "c1.n0.rep1"), (0, 2, "c2.n0.rep2"),
                         (4, 1, "c3.n4.rep1"), (4, 2, "c4.n4.rep2")):
        counts = [0] * 4000
        counts[400] = 950
        counts[2000] = 50            # past 3 x the parked p50 of 400 ns
        _write_hist(occ, stem, counts, 0)
    _write_run(root, "nt", "s1mem", stamp, "ingress",
               [_row(n, rep, "ingress", "tracker")
                for n in (0, 4) for rep in (1, 2)])
    # The SECOND tracker run reads 4 % longer -- ds section 11 item 5 says to
    # take the median of the two and record the spread.
    _write_run(root, "nt", "s1mem", stamp, "tor_wcilf",
               [_row(n, rep, "tor_wcilf", "tracker",
                     m2m_s0=str(110 * _ops(n)))     # 240 ticks, not 230
                for n in (0, 4) for rep in (1, 2)])
    ys = {0: [50.0 + 5.0 * min(k, 16) + 20.0 * max(0, k - 16) for k in KS],
          4: [80.0 + 5.0 * k for k in KS]}
    _write_burst(root, "s1mem", stamp,
                 [_burst_row(n, rep, k, ys[n][i])
                  for n in (0, 4) for rep in (1, 2)
                  for i, k in enumerate(KS)])
    return root, stamp


def test_reduce_end_to_end(tree, red, tmp_path):
    root, stamp = tree
    rows, pairs, burst, paths, _ = red.reduce_all(
        root, stamp, False, os.path.join(root, "out"))
    by_n = {r["threads"]: r for r in rows}
    assert set(by_n) == {0, 4}
    assert all(os.path.exists(p) for p in paths)

    r0, r4 = by_n[0], by_n[4]
    assert r0["kernel"] == "nt" and r0["arm"] == "s1mem"
    assert r0["point"] == "parked" and r4["point"] == "top"
    assert r0["ncells"] == 2 and r0["nvalid"] == 2

    # 230 ticks per delivered line at 2.3 GHz is 100 ns, at BOTH rungs.
    assert r0["irq_res"] == pytest.approx(100.0)
    assert r0["class_res"] == pytest.approx(100.0)
    assert r4["class_res"] == pytest.approx(100.0)
    # The M2M AD ingress pair: 460 ticks per line.
    assert r0["m2m_rxc_ad_res"] == pytest.approx(200.0)
    # The iMC pair is on the DCLK, not the uncore clock: 240 / 2.4 = 100 ns.
    # And only ONE of the two: this is an `nt` run, so the probe opened the
    # WRITE flavour of the iMC handle and the RPQ occupancy is the counter
    # nobody programmed.  A reducer that divided it by the real RPQ_INSERTS
    # beside it would put a manufactured 0.0 ns on the bar.
    assert r0["wpq_res_ns"] == pytest.approx(100.0)
    assert r0["rpq_res_ns"] is None, "an `nt` run has no RPQ occupancy to divide"
    # Two runs measured the tracker; the summary takes their median.
    assert r0["m2m_tracker_res"] == pytest.approx((100.0 + 240 / 2.3) / 2)

    # Core is measured once, at the parked rung, and copied down.
    assert r0["core_ns"] == pytest.approx(200.0)      # 400 - 100 - 100
    assert r4["core_ns"] == pytest.approx(200.0)
    # nt on Path 2: core + irq + class + m2m_rxc_ad (no CMS runs in this tree,
    # and no write tracker set, so those terms are absent rather than zero).
    assert r0["sum_visible_ns"] == pytest.approx(600.0)
    assert r0["gap_ns"] == pytest.approx(400.0 - 600.0)
    assert r4["gap_ns"] == pytest.approx(800.0 - 600.0)

    # The core side under the `store` set: a COUNT, not a residency.
    assert r0["vc_res_ns"] is None
    assert r0["vc_ins_per_sample"] == pytest.approx(1.0)
    assert r0["vc_fb_full_frac"] == pytest.approx(0.25)
    assert r0["vc_bound_stores_frac"] == pytest.approx(0.20)
    # The pressure cores only exist at a loaded rung.
    assert r0["press_ins_per_line"] is None
    assert r4["press_ins_per_line"] == pytest.approx(1.0)
    assert r4["press_fb_full_frac"] == pytest.approx(0.25)

    # 50 of 1 000 samples sit past 3 x the parked p50.
    assert r0["stall_frac"] == pytest.approx(0.05)
    # Every identity reads 1.0 by construction, so nothing is dropped.
    assert r0["ident_fail"] == "" and r4["ident_fail"] == ""


def test_pairs_table_records_the_reproduction_spread(tree, red):
    root, stamp = tree
    _, pairs, _, _, _ = red.reduce_all(root, stamp, False,
                                       os.path.join(root, "out"))
    got = {(p["pair"], p["threads"]): p for p in pairs}
    tr = got[("m2m_tracker", 0)]
    assert tr["box"] == "m2m"
    assert len(tr["source_run"].split(";")) == 2
    # (104.35 - 100) / 102.17
    assert tr["spread"] == pytest.approx(0.0426, abs=1e-3)
    assert tr["ident_expect"] == 1.0 and tr["ident_ok"] == 1
    # A pair measured by ONE run has no spread to report.
    assert got[("irq", 0)]["spread"] is None
    assert got[("irq", 0)]["source_run"].endswith("_ingress")


def test_a_failed_identity_is_named_and_left_out_of_the_sum(tmp_path, red):
    """ds section 5.2 G-ident-load / section 11 item 4."""
    root = str(tmp_path)
    rows = [_row(n, 1, "ingress", "tracker") for n in (0, 4)]
    rows[1]["tor_inserts"] = str(_ops(4) // 4)     # 0.25 per line, not 1.0
    _write_run(root, "nt", "s1mem", "T", "occ",
               [_row(n, 1, "occ", "rxc_wpqcrd") for n in (0, 4)])
    _write_run(root, "nt", "s1mem", "T", "tor_wcilf",
               [_row(n, 1, "tor_wcilf", "tracker") for n in (0, 4)])
    _write_run(root, "nt", "s1mem", "T", "ingress", rows)
    out, _, _, _, _ = red.reduce_all(root, "T", False,
                                     os.path.join(root, "out"))
    by_n = {r["threads"]: r for r in out}
    assert by_n[0]["ident_fail"] == ""
    assert "irq" in by_n[4]["ident_fail"].split(";")
    # irq_res is still REPORTED -- it is just not summed.
    assert by_n[4]["irq_res"] is not None
    assert by_n[4]["sum_visible_ns"] == pytest.approx(
        by_n[0]["sum_visible_ns"] - by_n[0]["irq_res"])


def test_the_parked_rung_does_not_judge_the_pressure_cores(tmp_path, red):
    """A probe that writes zeros rather than blanks for the unopened pressure
    counters must not make every parked row report an identity failure: at
    N = 0 there is no pressure for the identity to be about."""
    root = str(tmp_path)
    zero = {"press_set": "store", "press_ncpu": "0", "press_c0": "0",
            "press_c1": "0", "press_c2": "0", "press_c3": "0",
            "press_po_c0": "0"}
    _write_run(root, "nt", "s1mem", "T", "occ",
               [_row(0, 1, "occ", "rxc_wpqcrd", **zero)])
    rows, pairs, _, _, _ = red.reduce_all(root, "T", False,
                                          os.path.join(root, "out"))
    assert rows[0]["ident_fail"] == ""
    pr = [p for p in pairs if p["pair"] == "press"][0]
    assert pr["ident_expect"] is None and pr["ident_ok"] == ""


def test_cms_pairs_carry_both_the_socket_and_the_cha_x_tile(tmp_path, red):
    """The CMS runs contribute two different numbers from one program: the
    socket average and CHA X's own tile (ds section 5.2 G-ident)."""
    root = str(tmp_path)
    _write_run(root, "nt", "s1mem", "T", "occ",
               [_row(0, 1, "occ", "rxc_wpqcrd")])
    _write_run(root, "nt", "s1mem", "T", "cms_rx_bl",
               [_row(0, 1, "cms_rx_bl", "tracker",
                     cms_tile_x_s0=str(92 * 1000), cms_tile_x_s1="1000")])
    rows, pairs, _, _, _ = red.reduce_all(root, "T", False,
                                          os.path.join(root, "out"))
    r = rows[0]
    assert r["cms_rx_bl_res"] == pytest.approx(100.0)
    assert r["cms_rx_bl_x_res"] == pytest.approx(40.0)   # 92 000 / 1 000 / 2.3
    x = [p for p in pairs if p["pair"] == "cms_rx_bl_x"][0]
    assert x["box"] == "cms" and x["ident_expect"] == 1.0
    assert x["ident_ok"] == 1


def test_path4_gets_the_home_side_aliases_and_does_not_sum_them(tmp_path,
                                                                red):
    """On the s0mem arm the M2M and iMC handles are opened on the HOME socket
    (--mem-node 0), so every M2M and WPQ number in the row is the home side's.
    It gets a second name that says so, and the chain does NOT add it: those
    queues sit inside the requester's TOR entry (ds section 7.3)."""
    root = str(tmp_path)
    _write_run(root, "nt", "s0mem", "T", "occ",
               [_row(0, 1, "occ", "tracker")])
    _write_run(root, "nt", "s0mem", "T", "ingress",
               [_row(0, 1, "ingress", "tracker")])
    _write_run(root, "nt", "s0mem", "T", "tor_wcilf",
               [_row(0, 1, "tor_wcilf", "tracker")])
    rows, _, _, _, _ = red.reduce_all(root, "T", False,
                                      os.path.join(root, "out"))
    r = rows[0]
    assert r["arm"] == "s0mem"
    assert r["m2m_tracker_res"] == pytest.approx(100.0)
    assert r["m2m_home_tracker_res"] == pytest.approx(100.0)
    assert r["wpq_home_res_ns"] == pytest.approx(r["wpq_res_ns"])
    # core + irq + class only: no M2M term, and no UPI run in this tree.
    assert r["sum_visible_ns"] == pytest.approx(r["core_ns"] + 200.0)
    # ... and the Path 2 arm keeps the `_home` names empty.
    _write_run(root, "nt", "s1mem", "T", "occ", [_row(0, 1, "occ", "tracker")])
    rows, _, _, _, _ = red.reduce_all(root, "T", False,
                                      os.path.join(root, "out"))
    p2 = [x for x in rows if x["arm"] == "s1mem"][0]
    assert p2["m2m_home_tracker_res"] is None
    assert p2["wpq_home_res_ns"] is None


def test_burst_table_fits_each_rung_and_flags_the_open_knee(tree, red):
    root, stamp = tree
    rows, _, burst, _, _ = red.reduce_all(root, stamp, False,
                                          os.path.join(root, "out"))
    n0 = [b for b in burst if b["threads"] == 0]
    n4 = [b for b in burst if b["threads"] == 4]
    assert len(n0) == len(KS) and len(n4) == len(KS)
    # G-burst's first condition: ALL_REQUESTS per burst is k.
    assert all(b["gate_burst"] == 1 for b in n0)
    assert n0[0]["wc_k_knee"] == 16.0
    assert n0[0]["wc_slope_above"] == pytest.approx(20.0)
    assert n0[0]["wc_pull_ns"] == pytest.approx(320.0)
    assert n0[0]["knee_open"] == 0
    # The loaded rung is a straight line: no knee, so no lifetime is claimed.
    assert n4[0]["knee_open"] == 1
    assert n4[0]["wc_pull_ns"] is None
    # ... and the four wc_* columns are merged into the summary's `nt` rows.
    by_n = {r["threads"]: r for r in rows}
    assert by_n[0]["wc_pull_ns"] == pytest.approx(320.0)
    assert by_n[0]["wc_k_knee"] == 16.0
    assert by_n[4].get("wc_pull_ns") is None


def test_target_mode_rows_contribute_nothing(tmp_path, red):
    """A `--targets` run in the same directory family has a commanded
    bandwidth on its x axis, not a thread count."""
    root = str(tmp_path)
    bad = _row(0, 1, "occ", "rxc_wpqcrd")
    bad["ladder_mode"] = "target"
    _write_run(root, "nt", "s1mem", "T", "occ", [bad])
    rows, _, _, _, _ = red.reduce_all(root, "T", False,
                                      os.path.join(root, "out"))
    assert rows == []


def test_invalid_cells_are_skipped_but_counted(tmp_path, red):
    root = str(tmp_path)
    bad = _row(0, 1, "occ", "rxc_wpqcrd")
    bad["valid"] = "0"
    bad["lat_p50_ns"] = "99999"
    _write_run(root, "nt", "s1mem", "T", "occ",
               [bad, _row(0, 2, "occ", "rxc_wpqcrd")])
    rows, _, _, _, _ = red.reduce_all(root, "T", False,
                                      os.path.join(root, "out"))
    assert rows[0]["ncells"] == 2 and rows[0]["nvalid"] == 1
    assert rows[0]["p50"] == pytest.approx(400.0)


def test_phase0_reads_the_p0_directories(tmp_path, red):
    root = str(tmp_path)
    d = os.path.join(root, "log", "host_bw_lat",
                     "qchain_nt_s1mem_T_p0_occ")
    os.makedirs(os.path.join(d, "raw_datadir"))
    with open(os.path.join(d, "result.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=HDR)
        w.writeheader()
        w.writerow(_row(0, 1, "occ", "rxc_wpqcrd"))
    with open(os.path.join(d, "manifest.json"), "w") as fh:
        json.dump({"cha_active_s1": 32}, fh)
    assert red.run_dir(root, "nt", "s1mem", "T", "occ", True) == d
    rows, _, _, _, _ = red.reduce_all(root, "T", True,
                                      os.path.join(root, "out"))
    assert len(rows) == 1
    # ... and the phase-1 name is a DIFFERENT directory, so a phase 0 run can
    # never be reduced as if it were the campaign.
    assert red.run_dir(root, "nt", "s1mem", "T", "occ",
                       False).endswith("T_occ")


# ------------------------------------------------------- the frozen headers

DS_SUMMARY = [
    "kernel", "arm", "threads", "point", "ach_total_gib_s", "ach_press_gib_s",
    "probe_gib_s",
    "p25", "p50", "p75", "p95", "stall_frac", "core_ns",
    "vc_res_ns", "vc_ins_per_sample", "vc_fb_full_frac",
    "vc_bound_stores_frac",
    "press_res_ns", "press_ins_per_line", "press_fb_full_frac",
    "press_bound_stores_frac",
    "cms_tx_h_ad_res", "cms_tx_v_ad_res", "cms_tx_h_bl_res", "cms_tx_v_bl_res",
    "cms_rx_ad_res", "cms_rx_bl_res", "cms_rx_ad_x_res", "cms_rx_bl_x_res",
    "cms_crd_stall_frac",
    "irq_res", "rej_per_ins", "class_res", "class_ins_op",
    "m2m_rxc_ad_res", "m2m_tracker_res", "m2m_wr_posted_res",
    "m2m_wr_nonposted_res",
    "m2m_tracker_ins_op", "m2m_wr_posted_ins_op", "m2m_wr_nonposted_ins_op",
    "m2m_wpq_nocrd_frac",
    "wpq_res_ns", "rpq_res_ns", "cas_rd_op", "cas_wr_op", "dir_lk_op",
    "dir_up_op",
    "m3_rxc_adreq_res", "m3_rxc_blwb_res", "m3_rxc_adreq_ins_op",
    "m3_rxc_blwb_ins_op",
    "m3_flq_ad_req_res", "m3_flq_ad_rsp_home_res", "m3_flq_bl_wb_res",
    "m3_flq_bl_ncb_res",
    "upi_txl_res", "upi_rxl_home_res", "m3_cms_home_bl_res",
    "rrq_res", "wbq_res", "rrq_ins_op", "wbq_ins_op",
    "m2m_home_tracker_res", "m2m_home_wr_posted_res",
    "m2m_home_wr_nonposted_res", "wpq_home_res_ns",
    "wc_pull_ns", "wc_k_knee", "wc_slope_below", "wc_slope_above",
    "ident_fail", "sum_visible_ns", "gap_ns", "ncells", "nvalid",
    # appended 2026-09-04 (ds section 7.3): the probe's mean latency
    "mean"]

DS_PAIRS = ["kernel", "arm", "threads", "pair", "box", "res_ns", "ins_op",
            "ident_expect", "ident_ok", "spread", "source_run"]

DS_BURST = ["arm", "threads", "k", "burst_p25", "burst_p50", "burst_p75",
            "burst_p95", "burst_count", "all_req_per_burst", "gate_burst",
            "wc_k_knee", "wc_slope_below", "wc_slope_above", "wc_pull_ns",
            "fit_sse", "knee_open"]


def test_the_three_headers_are_the_ds_ones(tree, red):
    """ds sections 7.3 and 7.3b, quoted column by column.  The lists above are
    typed out from the ds, not imported from the reducer: importing them would
    make this test agree with any rename."""
    assert red.COLS == DS_SUMMARY
    assert red.PAIR_COLS == DS_PAIRS
    assert red.BURST_COLS == DS_BURST
    root, stamp = tree
    _, _, _, paths, _ = red.reduce_all(root, stamp, False,
                                       os.path.join(root, "out"))
    for path, want in zip(paths, (DS_SUMMARY, DS_PAIRS, DS_BURST)):
        with open(path) as fh:
            assert next(csv.reader(fh)) == want


def test_every_pair_writes_into_a_frozen_column(red):
    """A pair whose residency column is not in the summary schema would be
    measured and then silently dropped.

    A pair may have NO residency column (p[5] is None) -- the BL flow queue's
    three inserts candidates are counts with no occupancy beside them, and
    they exist to be JUDGED by the identity gate rather than summed onto a
    bar.  Those go out through qchain_pairs.csv, which is long-format, and
    adding them to the frozen summary header would break ds section 7.3."""
    for p in red.PAIRS:
        if p[5] is None:
            assert p[6], "%s carries neither a residency nor an inserts column" % p[0]
            assert p[6] not in red.COLS, (
                "%s has no residency, so its inserts column must stay out of "
                "the frozen summary header" % p[0])
            continue
        assert p[5] in red.COLS, p[0]
        if p[6]:
            assert p[6] in red.COLS, p[0]


def test_the_bl_flow_queue_pairs_its_own_bit(red):
    """ds section 12 deviation A.

    The probe programs ONE occupancy and THREE inserts bits per BL set:
    slot 0 is the occupancy on this set's bit, slots 1/2/3 are inserts on bits
    0/1/2.  `m3_flq_bl_wb`'s occupancy is on bit 1 (slot 2's inserts) and
    `m3_flq_bl_ncb`'s on bit 2 (slot 3's).  Pairing either with slot 1 would
    divide one message class by another and report it in nanoseconds, and no
    gate can see that -- the identity gate judges the inserts side only."""
    by = dict((p[0], p) for p in red.PAIRS)
    row = {"upi_r0": "1000", "upi_r1": "1", "upi_r2": "10", "upi_r3": "100",
           "window_s": "2"}
    occ, ins, _ = by["m3_flq_bl_wb"][4](row)
    assert (occ, ins) == (1000.0, 10.0), "wb must pair slot 0 with slot 2"
    occ, ins, _ = by["m3_flq_bl_ncb"][4](row)
    assert (occ, ins) == (1000.0, 100.0), "ncb must pair slot 0 with slot 3"
    # The three candidates are inserts-only: no occupancy, so no residency.
    for name, slot in (("m3_flq_bl_ins_b0", 1.0),
                       ("m3_flq_bl_ins_b1", 10.0),
                       ("m3_flq_bl_ins_b2", 100.0)):
        occ, ins, _ = by[name][4](row)
        assert occ is None and ins == slot, name
        assert by[name][5] is None, name
    # And none of them carries an expectation on either kernel: which bit the
    # write uses is the measurement (ds section 6 item 8).
    for name in ("m3_flq_bl_ins_b0", "m3_flq_bl_ins_b1", "m3_flq_bl_ins_b2"):
        for k in red.KERNELS:
            assert red.IDENT[(name, k)] is None


# =====================================================================
# THE RUNNER (ds part 1 sections 4.1-4.3 and 9 item 19, part 2 Task 5 step 4).
# NO HARDWARE, NO ROOT: every case below builds argv and compares strings.
# =====================================================================


def _qchain_args(runner):
    """The argparse namespace the runner's argv builders read, with the
    defaults main() would have set.  A class, not a Namespace, because that is
    what run_selfload_ladder.py's selftest uses and the two must stay
    comparable."""
    class A:
        reps = 3
        sample_window_s = "2"
        warmup_s = "2"
        samples = "16000"
        chunk_bytes = ""
        ws_per_core = ""
        map_in = "/tmp/map.txt"
        probe_cha = "auto"
        stamp = "20260904_000000"
        arms = "s1mem,s0mem"
        kernels = "rd,nt"
        threads = ""
        burst_k = runner.BURST_K
        family_lines = runner.FAMILY_LINES_DEFAULT
        burst_window_s_val = 0.2
        no_burst = False
        phase0 = False
    return A


def test_qchain_run_list_is_44_census_plus_2_burst(runner):
    """ds part 1 section 4.3: P2 is 2 x 10 runs, P4 is 2 x 12, and the two
    burst runs go last."""
    A = _qchain_args(runner)
    cells = runner.campaign(A)
    census = [c for c in cells if c["kind"] == "census"]
    burst = [c for c in cells if c["kind"] == "burst"]
    assert len(census) == 44
    assert len(burst) == 2
    assert [c["kind"] for c in cells][-2:] == ["burst", "burst"]
    for k in runner.KERNELS:
        assert len(runner.census_runs(k, "s1mem")) == 10
        assert len(runner.census_runs(k, "s0mem")) == 12
    # kernel outer, arm next (ds section 4.3).
    order = [(c["kernel"], c["arm"]) for c in census]
    assert order == sorted(order, key=lambda x: (runner.KERNELS.index(x[0]),
                                                 runner.ARMS.index(x[1])))


def test_qchain_rungs_and_point_names_match_the_ds_tables(runner):
    """ds part 1 section 4.1.  The rungs are the points the threads variant
    picked, written down; every rung has exactly one point name, and every
    curve starts at the unloaded control and ends at the full socket."""
    A = _qchain_args(runner)
    assert runner.THREADS[("rd", "s1mem")] == "0,10,16,31"
    assert runner.THREADS[("nt", "s1mem")] == "0,4,6,8,31"
    assert runner.THREADS[("rd", "s0mem")] == "0,10,12,31"
    assert runner.THREADS[("nt", "s0mem")] == "0,3,6,31"
    assert "plateau" in runner.POINT[("nt", "s1mem")]
    for c in runner.campaign(A):
        rungs = [x for x in c["threads"].split(",") if x]
        assert c["threads"] == runner.THREADS[(c["kernel"], c["arm"])]
        assert c["points"] == runner.POINT[(c["kernel"], c["arm"])]
        assert len(rungs) == len(c["points"])
        assert rungs[0] == "0" and rungs[-1] == "31"
        argv = runner.cell_argv(c, A)
        names = argv[argv.index("--point-names") + 1].split(",")
        assert names == c["points"]


def test_qchain_upi_sets_are_fully_covered_and_cms_home_is_alone(runner):
    """ds part 1 section 4.2 and section 9 item 14.  Run i on P4 takes
    UPI_SETS[i % 6], so each of the six appears twice; P2 opens no UPI handle;
    and `m3_cms_home` programs CMS events, which may not share an M3UPI
    instance with a non-CMS set -- one --upi-set per run is what enforces it."""
    A = _qchain_args(runner)
    for k in runner.KERNELS:
        p4 = runner.census_runs(k, "s0mem")
        upi = [x[2] for x in p4]
        assert set(upi) == set(runner.UPI_SETS)
        assert all(upi.count(s) == 2 for s in runner.UPI_SETS)
        assert upi[:6] == runner.UPI_SETS
        assert all(x[2] == "none" for x in runner.census_runs(k, "s1mem"))
        for grp, m2m, u in p4:
            argv = runner.probe_argv(k, "s0mem", (grp, m2m, u), "/tmp/o",
                                     runner.THREADS[(k, "s0mem")], A)
            assert argv.count("--upi-set") == 1
            assert argv[argv.index("--upi-set") + 1] == u


def test_qchain_unavailable_m3_cms_home_becomes_none(runner):
    """ds part 2 Task 5 step 2.  If the M3UPI CMS events do not count on this
    box, that set is replaced by `none` -- and by nothing else."""
    on = [x[2] for x in runner.census_runs("nt", "s0mem", m3_cms_home=True)]
    off = [x[2] for x in runner.census_runs("nt", "s0mem", m3_cms_home=False)]
    assert on.count("m3_cms_home") == 2
    assert "m3_cms_home" not in off
    assert off.count("none") == 2
    assert [x for x in off if x != "none"] == \
           [x for x in on if x != "m3_cms_home"]


def test_qchain_every_m2m_set_repeats_on_every_arm(runner):
    """ds part 1 section 4.2: each M2M set appears at least twice per arm, so
    every M2M residency has a repeat to be checked against (section 11 item
    5).  P4's two extra runs give `dir` and `tracker` a third, which is spare."""
    for k in runner.KERNELS:
        for arm in runner.ARMS:
            m2m = [x[1] for x in runner.census_runs(k, arm)]
            for s in ("dir", "tracker", "wr_posted", "wr_nonposted",
                      "rxc_wpqcrd"):
                assert m2m.count(s) >= 2


def test_qchain_class_window_belongs_to_its_kernel(runner):
    """`class` in P2_RUNS is a placeholder; census_runs resolves it, and one
    kernel must never carry another's TOR class window."""
    for k in runner.KERNELS:
        grps = [x[0] for x in runner.census_runs(k, "s1mem")]
        assert "class" not in grps
        assert runner.CLASS[k] in grps
        for other in runner.KERNELS:
            if other != k:
                assert runner.CLASS[other] not in grps


def test_qchain_home_side_groups_are_p4_only(runner):
    """P2 never leaves the socket, so it has no home-side TOR queue to read."""
    for k in runner.KERNELS:
        p2 = [x[0] for x in runner.census_runs(k, "s1mem")]
        p4 = [x[0] for x in runner.census_runs(k, "s0mem")]
        assert "torq_remote" in p4 and "torq_wbq" in p4
        assert "torq_remote" not in p2 and "torq_wbq" not in p2


def test_qchain_argv_shape(runner):
    """The census argv: never paced, the arm in --mem-node, the kernel in
    --pressure-dir, and --press-set equal to --vcore-set (ds part 2 Task 5
    step 2: --press-set = VCORE[kernel])."""
    A = _qchain_args(runner)
    av = runner.probe_argv("nt", "s0mem",
                           ("cms_tx_h_bl", "wr_nonposted", "m3_flq_bl_wb"),
                           "/tmp/o", runner.THREADS[("nt", "s0mem")], A)
    assert "--targets" not in av
    assert "--victim-op" not in av
    assert av[av.index("--mem-node") + 1] == "0"
    assert av[av.index("--pressure-dir") + 1] == "wr"
    assert av[av.index("--cha-group") + 1] == "cms_tx_h_bl"
    assert av[av.index("--m2m-set") + 1] == "wr_nonposted"
    assert av[av.index("--vcore-set") + 1] == "store"
    assert av[av.index("--press-set") + 1] == "store"
    assert av[av.index("--map-in") + 1] == "/tmp/map.txt"
    ar = runner.probe_argv("rd", "s1mem", ("occ", "dir", "none"), "/tmp/o",
                           runner.THREADS[("rd", "s1mem")], A)
    assert ar[ar.index("--mem-node") + 1] == "1"
    assert ar[ar.index("--vcore-set") + 1] == "offcore"
    assert ar[ar.index("--press-set") + 1] == "offcore"


def test_qchain_never_runs_a_tid_filtered_group(runner):
    """ds part 1 section 4.2's last line: the twin measured that FILTER0's tid
    does not act on occupancy at all, so tor_own / irq_own take no data here."""
    A = _qchain_args(runner)
    for c in runner.campaign(A):
        argv = runner.cell_argv(c, A)
        assert "tor_own" not in argv
        assert "irq_own" not in argv


def test_qchain_burst_argv_is_fixed_by_the_ds(runner):
    """ds part 1 section 4.2's burst paragraph: CHA group `occ`, M2M set `dir`,
    both core sets `store`, no UPI handle, and the k list passed whole."""
    A = _qchain_args(runner)
    av = runner.burst_argv("s1mem", "/tmp/o", runner.THREADS[("nt", "s1mem")],
                           0.2, A)
    assert "--probe-op-burst" in av
    assert av[av.index("--burst-k") + 1] == runner.BURST_K
    assert av[av.index("--cha-group") + 1] == "occ"
    assert av[av.index("--m2m-set") + 1] == "dir"
    assert av[av.index("--upi-set") + 1] == "none"
    assert av[av.index("--vcore-set") + 1] == "store"
    assert av[av.index("--press-set") + 1] == "store"
    assert av[av.index("--pressure-dir") + 1] == "wr"
    assert "--targets" not in av
    assert av[av.index("--sample-window-s") + 1] == "0.2"


def test_qchain_burst_k_list_straddles_the_knee(runner):
    """ds part 1 section 4.1 and gate G-burst's third condition.  A knee at
    either end of the list is not a measurement, and each segment of the
    two-line fit needs at least three points."""
    ks = [int(x) for x in runner.BURST_K.split(",")]
    assert ks == sorted(ks) and len(set(ks)) == len(ks)
    assert ks[0] == 1
    assert ks[-1] >= 64
    assert len([k for k in ks if k <= 12]) >= 3
    assert len([k for k in ks if k >= 24]) >= 3


def test_qchain_burst_window_obeys_the_family_bound(runner):
    """ds part 1 section 9 item 19: a window may not deliver more lines than
    the family holds, or a line is written twice and the burst stops measuring
    k separate WC buffers.  The bound is arithmetic here, not a gate."""
    ks = [int(x) for x in runner.BURST_K.split(",")]
    fam = runner.FAMILY_LINES_DEFAULT
    w = runner.burst_window_s(fam, ks)
    delivered = w * 1e9 / runner.BURST_LINE_NS_FLOOR + max(ks)
    assert delivered <= fam + 1e-6
    # Halving the family halves the window: the bound is linear in it.
    assert runner.burst_window_s(fam // 2, ks) < w
    # A family smaller than one burst has no legal window at all.
    assert runner.burst_window_s(10, [64]) == 0.0
    # And the bound this box can offer is BELOW the probe's own window floor,
    # which is why the runner refuses the burst runs by default and says so.
    # If this ever flips, the REFUSED message in main() is stale.
    assert w < runner.PROBE_WINDOW_FLOOR_S


def test_qchain_run_dirs_are_unique_and_mark_phase0(runner):
    """ds part 1 section 7.1.  The census marks phase 0 with an INFIX so the
    directory sorts beside its phase-1 siblings; the burst run has no group to
    name it by, so there the marker is a suffix."""
    A = _qchain_args(runner)
    cells = runner.campaign(A)
    assert len({c["out"] for c in cells}) == len(cells)
    assert runner.run_dir("nt", "s1mem", "S", "occ", True).endswith(
        "qchain_nt_s1mem_S_p0_occ")
    assert runner.run_dir("nt", "s1mem", "S", "occ", False).endswith(
        "qchain_nt_s1mem_S_occ")
    assert runner.burst_dir("s0mem", "S", True).endswith(
        "qchain_burst_nt_s0mem_S_p0")
    assert runner.burst_dir("s0mem", "S", False).endswith(
        "qchain_burst_nt_s0mem_S")


def test_qchain_phase0_is_ten_census_plus_one_burst(runner):
    """ds part 1 section 4.4: P2 `nt`, N in {0, 31}, one rep, all ten census
    runs so every M2M set is exercised, plus one burst run."""
    A = _qchain_args(runner)
    A.phase0 = True
    A.threads = "0,31"
    A.reps = 1
    A.kernels = "nt"
    A.arms = "s1mem"
    p0 = runner.phase0_campaign(A)
    assert len(p0) == 11
    assert len([c for c in p0 if c["kind"] == "burst"]) == 1
    assert all(c["kernel"] == "nt" and c["arm"] == "s1mem" for c in p0)
    assert sorted({c["m2m_set"] for c in p0}) == \
        ["dir", "rxc_wpqcrd", "tracker", "wr_nonposted", "wr_posted"]
    assert all("_p0_" in c["out"] or c["out"].endswith("_p0") for c in p0)
    for c in p0:
        argv = runner.cell_argv(c, A)
        assert argv[argv.index("--threads") + 1] == "0,31"
        # Two rungs, two point names -- not the five of the full P2 nt curve.
        assert argv[argv.index("--point-names") + 1] == "parked,top"


def test_qchain_rig_lock_is_opened_in_append_mode():
    """ds part 1 section 9 danger 1 (twin item 1).  The lock file carries a
    hand-written history of who held the rig; a "w" open destroys it, and the
    exclusion is the flock alone."""
    src = open(RUNNER).read()
    assert 'open(RIGLOCK, "a")' in src
    assert 'open(RIGLOCK, "w")' not in src


def test_qchain_does_not_import_the_ladder_runner(runner):
    """ds part 2 Task 5 step 1: the two runners stand alone.  The ladder's
    script must stay exactly as it was when it took the data this campaign is
    checked against, so nothing here may reach into it.  Its NAME is all over
    the prose -- that is where the two campaigns are compared -- so the check
    is on the import lines and on where the reducer path points."""
    src = open(RUNNER).read()
    for line in src.splitlines():
        t = line.strip()
        if t.startswith("import ") or t.startswith("from "):
            assert "selfload" not in t, t
    assert runner.REDUCER.endswith("reduce_selfload_qchain.py")
    assert "run_selfload_ladder" not in sys.modules


def test_qchain_selftest_exits_clean():
    rc = subprocess.call([sys.executable, RUNNER, "--selftest"])
    assert rc == 0
