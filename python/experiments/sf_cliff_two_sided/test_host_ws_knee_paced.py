"""The pure half of the fixed-rate (paced) host_ws_knee additions.

Spec: doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md §5.1 (checks 9-11,
`saturated`) and §4.1 (admission, the frozen order). Covers
plot_host_ws_knee.py's checks and summary columns and
run_host_ws_knee_paced.py's offline verdicts.

No hardware, no run directories, no matplotlib import.
"""
import os
import subprocess
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from plot_host_ws_knee import MIB, build_summary, sanity_checks  # noqa: E402
import run_host_ws_knee_paced as D  # noqa: E402

PROBE = os.path.join(D.REPO, "bin", "host_ws_knee_probe")
RSWB = os.path.join(D.REPO, "bin", "rsf_ws_bwlat_probe")

W3 = (1 * MIB, 2 * MIB, 4 * MIB)


def _row(W, mode, rep, arm="co", target="192.000", gib=192.0, min_w=2.9,
         ratio="1.0000", ok="1", sat="0", lat=120.0, h2d="0.0"):
    """One schema-2 result.csv row, as csv.DictReader returns it."""
    paced = float(target) > 0 and arm == "co"
    return {
        "arm": arm, "mode": mode, "rep": str(rep), "rc": "0",
        "host_ws_bytes": str(W), "overlap_frac": "1.0" if arm == "co" else "0",
        "bstat_ok": "1", "host_threads": "64", "host_physical_cores": "32",
        "host_range_policy": "per_core_shared_by_smt_even_odd_lines",
        "host_gib_s": "%.4f" % gib, "host_min_worker_gib_s": "%.4f" % min_w,
        "latency_ns_avg": "%.2f" % (lat if mode == "lat" else 0.0),
        "bw_gib_s": "%.4f" % (23.5 if mode == "bw" else 0.0),
        "h2d_per_op": h2d, "device_lines": "4096", "device_loops": "512",
        "device_completed_ops": str(4096 * 512),
        "device_window_bytes": "262144",
        "host_rate_gib_s_target": target,
        "host_rate_ratio": ratio if paced else "",
        "host_min_worker_ratio": "0.97" if paced else "",
        "rate_ok": ok if paced else "", "host_saturated": sat if paced else "",
        "host_prefetch": "off",
    }


def _ladder(**kw):
    """3 W points x 2 modes x 3 reps of co cells, plus solo anchors."""
    rows = []
    for rep in (1, 2, 3):
        for mode in ("lat", "bw"):
            rows.append(_row(0, mode, rep, arm="solo_before", **kw))
            for W in W3:
                rows.append(_row(W, mode, rep, lat=130.0 if W == 4 * MIB else 120.0,
                                 h2d="0.2" if W == 4 * MIB else "0.0", **kw))
    return rows


MANIFEST_OK = {"host_threads_per_core": 2, "host_physical_cores": 32,
               "host_layout": "fixed_4MiB_per_physical_core_prefix_sweep",
               "host_rate_admission": {"ok": True, "worker_floor_gib_s": 4.0}}


def _check(checks, n):
    return next(c for c in checks if c[1].startswith("%d." % n))


def test_all_rate_ok_passes_checks_9_10_11():
    rows = _ladder()
    s = build_summary(rows, "t")
    checks = sanity_checks(rows, s, MANIFEST_OK)
    for n in (9, 10, 11):
        assert _check(checks, n)[0], _check(checks, n)[1]
    assert all(p["valid"] == 1 for p in s)
    assert all(p["n_rate_ok"] == 6 and p["n_saturated"] == 0 for p in s)


def test_a_missed_rate_that_is_not_saturated_fails_check_9_and_the_point():
    rows = _ladder()
    bad = next(r for r in rows if r["arm"] == "co" and r["host_ws_bytes"] == str(2 * MIB))
    bad.update(host_rate_ratio="0.8000", rate_ok="0", host_saturated="",
               host_gib_s="153.6")
    s = build_summary(rows, "t")
    assert not _check(sanity_checks(rows, s, MANIFEST_OK), 9)[0]
    at2 = next(p for p in s if p["host_ws_bytes"] == 2 * MIB)
    assert at2["valid"] == 0 and at2["host_rate_ratio_min"] == 0.8
    # ... and the SAME cell marked saturated is kept (drawn hollow).
    bad["host_saturated"] = "1"
    s = build_summary(rows, "t")
    assert _check(sanity_checks(rows, s, MANIFEST_OK), 9)[0]
    at2 = next(p for p in s if p["host_ws_bytes"] == 2 * MIB)
    assert at2["valid"] == 1 and at2["n_saturated"] == 1


def test_a_15_percent_spread_fails_check_10():
    rows = _ladder()
    for r in rows:
        if r["arm"] == "co" and r["host_ws_bytes"] == str(4 * MIB):
            r["host_gib_s"] = "%.4f" % (192.0 * 1.15)
    s = build_summary(rows, "t")
    assert not _check(sanity_checks(rows, s, MANIFEST_OK), 10)[0]


def test_a_paced_run_without_the_admission_certificate_fails_check_11():
    rows = _ladder()
    s = build_summary(rows, "t")
    m = dict(MANIFEST_OK)
    del m["host_rate_admission"]
    assert not _check(sanity_checks(rows, s, m), 11)[0]
    m["host_rate_admission"] = {"ok": False}
    assert not _check(sanity_checks(rows, s, m), 11)[0]


def test_an_unpaced_run_is_not_applicable_for_9_10_11():
    rows = _ladder(target="-1", gib=400.0)
    rows[3]["host_gib_s"] = "1700.0"        # the free-running ladder varies
    s = build_summary(rows, "t")
    checks = sanity_checks(rows, s, {k: v for k, v in MANIFEST_OK.items()
                                     if k != "host_rate_admission"})
    for n in (9, 10, 11):
        assert _check(checks, n)[0], _check(checks, n)[1]
    assert all(p["n_rate_ok"] == "" and p["host_rate_ratio_min"] == ""
               for p in s)


def test_a_schema_1_row_reads_as_unpaced():
    rows = _ladder()
    for r in rows:
        for k in ("host_rate_gib_s_target", "host_rate_ratio",
                  "host_min_worker_ratio", "rate_ok", "host_saturated",
                  "host_prefetch"):
            r.pop(k)
    s = build_summary(rows, "t")
    assert _check(sanity_checks(rows, s, None), 9)[0]


# ---- the driver's offline verdicts ----------------------------------------

def test_the_frozen_order_and_the_2026_08_14_argv():
    st = D.steps([192.0, 96.0], True)
    assert [s["name"] for s in st] == [
        "A0_calib", "A1_unpaced_pf_on", "A1b_unpaced_pf_off",
        "A2_paced_r192", "A3_paced_r96", "A4_paced_r192_chapmon"]
    assert [s["name"] for s in D.steps([192.0, 96.0], False)][-1] == "A3_paced_r96"
    a1 = D.argv_for(st[1], "0000:bd:00.1", "OUT")
    # The bridge ladder is the 2026-08-14 argv plus ONLY the two new flags.
    old = ["--bdf", "0000:bd:00.1"] + D.BASE_ARGS
    assert a1[1:1 + len(old)] == old
    assert a1[1 + len(old):] == ["--host-rate-gib-s", "-1", "--host-prefetch",
                                 "on", "--out-dir", "OUT"]
    # Spec rev 4: the page policy is appended only when asked for.
    a1p = D.argv_for(st[1], "0000:bd:00.1", "OUT", "4k", 7)
    assert a1p[1 + len(old):] == ["--host-rate-gib-s", "-1", "--host-prefetch",
                                  "on", "--host-page", "4k",
                                  "--host-page-seed", "7", "--out-dir", "OUT"]
    a0 = D.argv_for(st[0], "0000:bd:00.1", "OUT")
    assert a0[a0.index("--host-ws-start") + 1] == "4M"
    assert a0[a0.index("--reps") + 1] == "3"
    a4 = D.argv_for(st[5], "0000:bd:00.1", "OUT")
    assert "--cha-pmon" in a4 and a4[a4.index("--host-rate-gib-s") + 1] == "192"


def test_only_selects_by_name_prefix_and_guards_admission():
    plan = D.steps([192.0, 96.0], True)
    assert [s["name"] for s in D.select_steps(plan, "A1")] == ["A1_unpaced_pf_on"]
    assert [s["name"] for s in D.select_steps(plan, "A0,A1")] == \
        ["A0_calib", "A1_unpaced_pf_on"]
    assert len(D.select_steps(plan, "")) == 6
    for bad in ("A2", "A9"):              # paced without A0; no such step
        try:
            D.select_steps(plan, bad)
        except SystemExit as e:
            assert "REFUSED" in str(e)
        else:
            raise AssertionError("--only %s was not refused" % bad)


def test_admission_is_r_over_64_against_0_8_of_the_floor():
    a0 = [_row(4 * MIB, m, r, target="-1", min_w=v)
          for r, v in ((1, 4.0), (2, 4.2), (3, 3.8)) for m in ("lat", "bw")]
    certs = D.admission(a0, [192.0, 96.0])
    assert certs[0]["worker_floor_gib_s"] == 4.0
    assert certs[0]["R_per_worker"] == 3.0 and certs[0]["ok"]      # 3.0 <= 3.2
    assert certs[1]["ok"]
    assert not D.admission(a0, [256.0, 96.0])[0]["ok"]              # 4.0 > 3.2
    assert D.admission([], [192.0, 96.0]) is None


def test_a_witness_that_reads_zero_everywhere_is_dead():
    co = dict(arm="co", rc="0")
    live = [dict(co, h2d_cxldp="0", h2d_cxlcm="0"),
            dict(co, h2d_cxldp="881582", h2d_cxlcm="881590")]
    dead = [dict(co, h2d_cxldp="0", h2d_cxlcm="0")] * 3
    # a solo arm or a failed cell does not vote; empty columns are "off"
    dead += [dict(arm="solo_before", rc="0", h2d_cxldp="5", h2d_cxlcm="5"),
             dict(arm="co", rc="1", h2d_cxldp="5", h2d_cxlcm="5"),
             dict(co, h2d_cxldp="", h2d_cxlcm="")]
    off = [dict(co, h2d_cxldp="", h2d_cxlcm="")] * 3
    assert not D.h2d_dead(live)
    assert D.h2d_dead(dead)
    assert not D.h2d_dead(off)
    assert not D.h2d_dead([])


def test_saturated_needs_the_unpaced_ladder_to_be_no_better():
    a1b = [_row(4 * MIB, m, r, target="-1", min_w=3.1)
           for r in (1, 2, 3) for m in ("lat", "bw")]
    cell = _row(4 * MIB, "lat", 1, min_w=2.9, ratio="0.9000", ok="0")
    assert D.classify_saturated([cell], a1b) == 1                   # 3.1 <= 3.19
    assert cell["host_saturated"] == "1"
    cell = _row(4 * MIB, "lat", 1, min_w=2.0, ratio="0.6000", ok="0")
    assert D.classify_saturated([cell], a1b) == 0                   # 3.1 > 2.2
    assert cell["host_saturated"] == "0"
    ok_cell = _row(4 * MIB, "lat", 1, min_w=3.0)                     # rate_ok 1
    assert D.classify_saturated([ok_cell], a1b) == 0


def test_check_12_only_warns_outside_the_band():
    assert D.knee_band_warning(int(3.5 * MIB)) is None
    assert D.knee_band_warning(int(3.75 * MIB)) is None
    assert "outside" in D.knee_band_warning(int(3.25 * MIB))
    assert "no latency knee" in D.knee_band_warning(None)


# ---- the dry runs: no root, no FPGA --------------------------------------

def test_the_driver_dry_run_prints_every_step():
    p = subprocess.run([sys.executable, os.path.join(HERE, "run_host_ws_knee_paced.py"),
                        "--dry-run", "--with-chapmon"], capture_output=True, text=True)
    assert p.returncode == 0, p.stderr
    assert sum(1 for ln in p.stdout.splitlines()
               if "bin/host_ws_knee_probe" in ln) == 6


@pytest.mark.skipif(not os.path.exists(PROBE), reason="bin/host_ws_knee_probe not built")
def test_the_probe_dry_run_header_and_its_refusals(tmp_path):
    p = subprocess.run([PROBE, "--dry-run", "--host-rate-gib-s", "192",
                        "--out-dir", str(tmp_path / "ok")],
                       capture_output=True, text=True)
    assert p.returncode == 0, p.stderr
    with open(tmp_path / "ok" / "result.csv") as f:
        hdr = f.readline().strip().split(",")
    assert len(hdr) == 81
    assert hdr[-28:-22] == ["host_threads_per_core", "host_walk_version",
                            "host_walk_stride_bytes", "host_walk_bytes_per_iter",
                            "host_measure_seconds", "host_measure_load_bytes"]
    assert hdr[-1] == "gate_flags"
    for i, bad in enumerate((["--host-rate-gib-s", "0"], [],
                             ["--host-rate-gib-s", "-2"],
                             ["--host-rate-gib-s", "192", "--host-prefetch", "maybe"],
                             ["--host-rate-gib-s", "192", "--host-page", "1g"])):
        q = subprocess.run([PROBE, "--dry-run", *bad, "--out-dir",
                            str(tmp_path / ("bad%d" % i))],
                           capture_output=True, text=True)
        assert q.returncode != 0 and "REFUSED" in q.stderr, (bad, q.stderr)
    # Spec rev 4: the page policy is parsed, echoed and recorded.
    k = subprocess.run([PROBE, "--dry-run", "--host-rate-gib-s", "-1",
                        "--host-page", "4k", "--host-page-seed", "7",
                        "--out-dir", str(tmp_path / "k4")],
                       capture_output=True, text=True)
    assert k.returncode == 0 and "host_page 4k (seed 7)" in k.stdout, k.stderr


def test_schema3_32c1t_explicit_ladder_dry_run(tmp_path):
    ws = "1M,4M,8M"
    p = subprocess.run([PROBE, "--dry-run", "--host-rate-gib-s", "-1",
                        "--host-threads-per-core", "1", "--host-ws-list", ws,
                        "--host-max-ws-per-core", "8M", "--out-dir",
                        str(tmp_path / "one")], capture_output=True, text=True)
    assert p.returncode == 0, p.stderr
    assert "32 physical cores x 1 worker(s) = 32 workers" in p.stdout
    assert "W ladder (3): 1.00MiB,4.00MiB,8.00MiB" in p.stdout


@pytest.mark.skipif(not os.path.exists(RSWB), reason="bin/rsf_ws_bwlat_probe not built")
def test_the_rsf_fixed_dry_run_plans_616_cells_in_both_orders(tmp_path):
    """Plan Task B-2: 2 modes x 4 paths x (7 x 5 + 6 x 7) cells, one `fixed`
    and one `balanced_unpaced` per (path, ws, rep), the order alternating."""
    p = subprocess.run([RSWB, "--dry-run", "--mode", "ac", "--op", "read",
                        "--ac-modes", "fixed,balanced_unpaced",
                        "--fixed-ops-s", "128e6", "--out-dir", str(tmp_path / "f")],
                       capture_output=True, text=True)
    assert p.returncode == 0, p.stderr
    assert "# A+C: 616 cells" in p.stdout
    orders = [ln.split("):", 1)[1].split() for ln in p.stdout.splitlines()
              if ln.startswith("# rep ") and "order" in ln]
    assert len(orders) == 7
    pairs = [tok.split(":")[1] for rep in orders for tok in rep]
    assert len(pairs) == 7 * 5 + 6 * 7 and set(pairs) == {"F>C", "C>F"}
    q = subprocess.run([RSWB, "--dry-run", "--mode", "ac",
                        "--ac-modes", "fixed,balanced_unpaced",
                        "--out-dir", str(tmp_path / "g")],
                       capture_output=True, text=True)
    assert q.returncode != 0 and "REFUSED" in q.stderr
