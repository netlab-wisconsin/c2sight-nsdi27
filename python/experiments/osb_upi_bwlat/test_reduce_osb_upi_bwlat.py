#!/usr/bin/env python3
"""Unit tests for the osb_upi_bwlat reducer.

WHAT THESE PIN, and why each is a way to publish a wrong headline:

  H0 / H3 / H5 MUST BE TOLD APART. All three produce a latency slope under
  load. Only the CONJUNCTION -- p_osb falls AND p_snoop stays ~1 AND
  exposed_gdir rises -- may be called "OSB backoff exposes GDir". A reducer
  that reported the slope alone would call pure link queueing a directory
  effect in every run.

  A REJECTED ARM POISONS ITS PAIR. exposed_gdir_ns is a difference; taken
  against an arm that failed its own construction gate it carries that arm's
  defect and looks like a result.

  EMPTY IS NOT ZERO. A pass that does not carry a counter writes an empty
  field; reading it as 0.0 would put "not measured" into the fit.

  A DUPLICATE CELL IS A HARD FAIL. Two rows for one cell means a resumed
  campaign appended to an interrupted cell, and picking one of them silently
  chooses an arm at random.

Run: python3 python/experiments/osb_upi_bwlat/test_reduce_osb_upi_bwlat.py
"""

import csv
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import reduce_osb_upi_bwlat as R           # noqa: E402

HEADER = (
    "schema_version,run_id,rep,order_idx,pass,logical_cell_id,"
    "probe_regime,pressure_dir,rate_level,home_socket,home_cha,"
    "fwd_home_chas,rev_home_chas,"
    "probe_cpu,probe_holder_cpus,fwd_reader_cpus,rev_reader_cpus,"
    "probe_ops,pressure_fwd_ops,pressure_rev_ops,window_ns,"
    "solo_before_p50_ns,loaded_p50_ns,solo_after_p50_ns,loaded_p25_ns,"
    "loaded_p75_ns,loaded_p95_ns,"
    "delta_latency_ns,bimodal,mode_lo_ns,mode_hi_ns,mode_lo_frac,"
    "osb_local_read_per_op,snoops_local_per_op,dir_lookup_snp_per_op,"
    "hitme_hit_per_op,"
    "osb_off_pwr_per_op,snoops_bcst_local_per_op,snoops_direct_local_per_op,"
    "fwd_read_gib_s,rev_read_gib_s,"
    "fwd_data_txl_all_data_s,rev_data_txl_all_data_s,"
    "fwd_req_txl_non_data_s,rev_req_txl_non_data_s,"
    "fwd_req_txq_inserts_s,rev_req_txq_inserts_s,"
    "fwd_req_txq_occ_per_clk,rev_req_txq_occ_per_clk,"
    "s1_txl0p_frac,s0_txl0p_frac,"
    "s1_imc_rd_per_press_op,s1_imc_wr_per_press_op,s0_imc_rd_per_press_op,"
    "s0_imc_wr_per_press_op,"
    "upi_link_count,upi_max_link_share,hot_floor_ns,aperf_mperf,mismatches,"
    "gate_bits,rc")

NAMES = HEADER.split(",")
ALL_PASS = "1" * 12


def row(regime, direction, rate, rep=0, pss="O", osb=1.0, snoop=1.0,
        dirl=1.0, hit=0.0, delta=0.0, x_fwd=1e9, x_rev=1e8,
        gate_bits=ALL_PASS, idx=0):
    d = {n: "" for n in NAMES}
    d.update({
        "schema_version": "2", "run_id": "T", "rep": str(rep),
        "order_idx": str(idx), "pass": pss,
        "logical_cell_id": f"r{rep:02d}.{direction}.{rate}.{pss}.{regime}",
        "probe_regime": regime, "pressure_dir": direction, "rate_level": rate,
        "home_socket": "1", "home_cha": "15",
        "probe_cpu": "36", "probe_ops": "9000", "window_ns": "18000000",
        "delta_latency_ns": str(delta), "bimodal": "0",
        "osb_local_read_per_op": str(osb),
        "snoops_local_per_op": str(snoop),
        "dir_lookup_snp_per_op": str(dirl),
        "hitme_hit_per_op": str(hit),
        # THE RETURNED-DATA columns: fwd reads S0 memory so its data leaves
        # S0, rev reads S1 so its data leaves S1. These are the x axis.
        "fwd_data_txl_all_data_s": str(x_fwd),
        "rev_data_txl_all_data_s": str(x_rev),
        "upi_link_count": "6", "mismatches": "0",
        "gate_bits": gate_bits, "rc": "0",
    })
    return d


def write_run(rows):
    d = tempfile.mkdtemp()
    with open(os.path.join(d, "result.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=NAMES)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    return d


def ladder(direction, points, rep=0):
    """points = [(rate, osb_g, snoop_g, delta_g, delta_h, x)]"""
    out = []
    for i, (rate, osb, snoop, dg, dh, x) in enumerate(points):
        xf, xr = (x, 1e8) if direction != "rev" else (1e8, x)
        out.append(row("gdir", direction, rate, rep=rep, osb=osb, snoop=snoop,
                       dirl=1.0, hit=0.0, delta=dg, x_fwd=xf, x_rev=xr,
                       idx=2 * i))
        out.append(row("hitme", direction, rate, rep=rep, osb=2.0, snoop=1.0,
                       dirl=0.0, hit=1.0, delta=dh, x_fwd=xf, x_rev=xr,
                       idx=2 * i + 1))
    return out


class TestSchema(unittest.TestCase):
    def test_column_count_is_enforced(self):
        d = tempfile.mkdtemp()
        with open(os.path.join(d, "result.csv"), "w") as fh:
            fh.write("a,b,c\n1,2,3\n")
        with self.assertRaises(R.ReduceError):
            R.load(d)

    def test_schema_version_is_enforced(self):
        """A row whose column count matches but whose version does not is the
        dangerous case: v1 and v2 differ by one column, so a hand-edited or
        half-migrated file can pass the width check and still mean something
        else. The version is checked per row, not once per file."""
        r = row("gdir", "fwd", "parked")
        r["schema_version"] = "1"
        with self.assertRaises(R.ReduceError):
            R.load(write_run([r]))
        r["schema_version"] = "3"
        with self.assertRaises(R.ReduceError):
            R.load(write_run([r]))

    def test_empty_is_not_zero(self):
        r = row("gdir", "fwd", "parked")
        r["osb_off_pwr_per_op"] = ""
        self.assertIsNone(R._f(r, "osb_off_pwr_per_op"))
        r["osb_off_pwr_per_op"] = "0"
        self.assertEqual(R._f(r, "osb_off_pwr_per_op"), 0.0)

    def test_duplicate_cell_is_a_hard_fail(self):
        rs = [row("gdir", "fwd", "parked"), row("gdir", "fwd", "parked")]
        with self.assertRaises(R.ReduceError):
            R.reduce_run(rs)


class TestPairing(unittest.TestCase):
    def test_pair_and_difference(self):
        rs = ladder("fwd", [("parked", 1.0, 1.0, 0.0, 0.0, 1e7)])
        p = R.reduce_run(rs)
        self.assertEqual(len(p), 1)
        self.assertEqual(p[0]["exposed_gdir_ns"], 0.0)

        rs = ladder("fwd", [("unpaced", 1.0, 1.0, 20.0, 6.0, 2e9)])
        p = R.reduce_run(rs)
        self.assertAlmostEqual(p[0]["exposed_gdir_ns"], 14.0)

    def test_missing_arm_yields_no_number(self):
        rs = [row("gdir", "fwd", "unpaced", delta=20.0)]
        p = R.reduce_run(rs)
        self.assertIsNone(p[0]["exposed_gdir_ns"])
        self.assertIn("missing hitme arm", p[0]["note"])

    def test_rejected_arm_poisons_its_pair(self):
        bad = "1" * 5 + "0" + "1" * 6          # press_memory failed (bit 5)
        rs = [row("gdir", "fwd", "unpaced", delta=20.0, gate_bits=bad),
              row("hitme", "fwd", "unpaced", osb=2.0, hit=1.0, dirl=0.0,
                  delta=6.0)]
        p = R.reduce_run(rs)
        self.assertEqual(p[0]["gdir_admitted"], 0)
        self.assertIsNone(p[0]["exposed_gdir_ns"])
        self.assertIn("press_memory", p[0]["note"])
        self.assertNotIn("press_cache", p[0]["note"])

    def test_not_required_is_not_a_failure(self):
        mask = "1" * 12
        mask = mask[:2] + "-" + mask[3:]       # hitme gate did not apply
        r = row("gdir", "off", "parked", gate_bits=mask)
        self.assertTrue(R.admitted(r))
        self.assertEqual(R.failed_gates(r), [])


class TestVerdict(unittest.TestCase):
    def _v(self, points, direction="fwd", **kw):
        rs = []
        for rep in range(3):
            rs += ladder(direction, points, rep=rep)
        s = R.summarise(R.reduce_run(rs))
        return R.verdict(s, **kw)[direction]

    def test_H0_no_backoff_no_slope(self):
        label, _ = self._v([("parked", 1.00, 1.0, 0.0, 0.0, 1e7),
                            ("0.500", 1.00, 1.0, 0.0, 0.0, 1e9),
                            ("unpaced", 1.00, 1.0, 0.0, 0.0, 2e9)])
        self.assertTrue(label.startswith("H0"), label)

    def test_H5_pure_queueing_is_not_a_directory_result(self):
        """The trap this reducer exists for: a clean latency slope with the
        OSB counter flat. Both arms slow down by the same amount, so the
        difference is zero and nothing was exposed."""
        label, _ = self._v([("parked", 1.00, 1.0, 0.0, 0.0, 1e7),
                            ("0.500", 1.00, 1.0, 4.0, 4.0, 1e9),
                            ("unpaced", 1.00, 1.0, 8.0, 8.0, 2e9)])
        self.assertTrue(label.startswith("H5"), label)

    def test_H3_all_three_facts(self):
        label, _ = self._v([("parked", 1.00, 1.0, 0.0, 0.0, 1e7),
                            ("0.500", 0.70, 1.0, 12.0, 4.0, 1e9),
                            ("unpaced", 0.20, 1.0, 30.0, 8.0, 2e9)])
        self.assertIn("H2+H3", label)

    def test_backoff_without_a_surviving_snoop_is_ambiguous(self):
        """p_osb fell AND the latency moved -- but the snoop went away too, so
        this is a different transaction and not a rescheduled one."""
        label, _ = self._v([("parked", 1.00, 1.0, 0.0, 0.0, 1e7),
                            ("unpaced", 0.20, 0.1, 30.0, 8.0, 2e9)])
        self.assertIn("AMBIGUOUS", label)

    def test_exposed_up_with_p_osb_flat_is_QUEUEING_not_backoff(self):
        """THE SHAPE THE COLD-READ TRAFFIC CLASS MAKES POSSIBLE, and the one
        the whole 2026-08-29 revision exists to stop being misread.

        The GDir arm slows relative to the matched HitMe arm -- exposed_gdir
        rises steadily -- but the OSB counter never moves. Under the retired
        clean-E pressure that combination was nearly impossible, so the
        difference-in-differences was treated as sufficient. It is not any
        more: a peer-memory cold read loads the TARGET socket's iMC, `rev`
        loads S1, and S1's DRAM is where the directory lives. The HitMe arm
        never reads the directory, so it pays nothing and the difference rises
        with no OSB involved.

        p_osb is the only discriminator, because iMC occupancy cannot move an
        OSB count. The verdict must say QUEUEING."""
        label, why = self._v([("parked", 1.00, 1.0, 0.0, 0.0, 1e7),
                              ("0.500", 1.00, 1.0, 14.0, 4.0, 1e9),
                              ("unpaced", 0.99, 1.0, 40.0, 8.0, 2e9)],
                             direction="rev")
        self.assertIn("QUEUEING", label)
        self.assertNotIn("backoff exposes", label)
        self.assertIn("H5'", label)
        # and it must name the socket whose controller is the suspect
        self.assertIn("S1", label)

    def test_a_real_backoff_is_reported_as_COVARIATION_not_isolation(self):
        """Even when all three facts hold, the pressure still loads the target
        socket's memory controller, so the claim that survives is
        'OSB backoff covaries with GDir exposure' -- not 'UPI caused it'."""
        label, _ = self._v([("parked", 1.00, 1.0, 0.0, 0.0, 1e7),
                            ("unpaced", 0.20, 1.0, 30.0, 8.0, 2e9)])
        self.assertIn("H2+H3", label)
        self.assertIn("COVARIES", label)

    def test_v1_rows_are_refused_not_converted(self):
        """A retired clean-E result.csv must not be reduced by this file. Its
        `fwd_txl_all_data_s` was socket 1's Tx; v2's `fwd_data_txl_all_data_s`
        is socket 0's, so a rename would parse and point the wrong way."""
        import csv as _csv
        import tempfile as _tf
        d = _tf.mkdtemp()
        v1 = HEADER.replace("fwd_home_chas,rev_home_chas", "pressure_chas")
        with open(os.path.join(d, "result.csv"), "w", newline="") as fh:
            fh.write(v1 + "\n")
            fh.write(",".join(["1"] * (v1.count(",") + 1)) + "\n")
        with self.assertRaises(R.ReduceError) as cm:
            R.load(d)
        self.assertIn("column", str(cm.exception).lower())
        _ = _csv

    def test_no_parked_baseline(self):
        label, _ = self._v([("unpaced", 0.2, 1.0, 30.0, 8.0, 2e9)])
        self.assertEqual(label, "NO DATA")

    def test_x_axis_follows_the_driven_direction(self):
        rs = ladder("rev", [("parked", 1.0, 1.0, 0.0, 0.0, 1e7),
                            ("unpaced", 1.0, 1.0, 5.0, 5.0, 3e9)])
        s = R.summarise(R.reduce_run(rs))
        top = max(s, key=lambda r: r["x_driven"])
        self.assertAlmostEqual(top["x_driven"], 3e9)
        self.assertAlmostEqual(top["rev_data_txl_all_data_s"], 3e9)


class TestSummary(unittest.TestCase):
    def test_median_not_mean(self):
        """One bursty rep must not drag the summary. The ambient traffic on
        the measured CHA is bursty by nature, so a single outlier rep is
        expected and the median is what survives it."""
        rs = (ladder("fwd", [("unpaced", 1.0, 1.0, 5.0, 5.0, 2e9)], rep=0) +
              ladder("fwd", [("unpaced", 1.0, 1.0, 5.0, 5.0, 2e9)], rep=1) +
              ladder("fwd", [("unpaced", 9.0, 1.0, 5.0, 5.0, 2e9)], rep=2))
        s = R.summarise(R.reduce_run(rs))
        self.assertEqual(s[0]["n"], 3)
        self.assertAlmostEqual(s[0]["p_osb_gdir"], 1.0)

    def test_rejected_rows_are_kept_but_not_summarised(self):
        bad = "1" * 9 + "0" + "11"
        rs = ladder("fwd", [("unpaced", 1.0, 1.0, 5.0, 5.0, 2e9)])
        rs[0]["gate_bits"] = bad
        p = R.reduce_run(rs)
        self.assertEqual(len(p), 1)            # kept
        self.assertEqual(R.summarise(p), [])   # not fitted


if __name__ == "__main__":
    unittest.main(verbosity=2)
