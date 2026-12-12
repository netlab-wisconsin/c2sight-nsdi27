"""Schema-3 checks that protect the experiment's interpretation."""
import math
import pytest
from test_host_ws_knee_paced import _row, MIB
from plot_host_ws_knee import build_summary


def sample_rows():
    rows = []
    for rep in (1, 2, 3):
        for mode in ("lat", "bw"):
            r = _row(4 * MIB, mode, rep, target="-1")
            r.update(schema_version="3", host_threads="32", host_threads_per_core="1",
                     host_load_gib_s="200" if mode == "lat" else "300",
                     h2d_req_s="100" if mode == "lat" else "200",
                     h2d_req_per_op="0.25" if mode == "lat" else "0.003",
                     device_bw_wall_gib_s="0" if mode == "lat" else "23.4",
                     device_hw_duty="0.8" if mode == "lat" else "0.99",
                     device_bw_axi_mean_ns="220" if mode == "lat" else "130",
                     bstat_ar_valid_p1="100", bstat_ar_stall_p1="10" if mode == "lat" else "2",
                     bstat_rd_inflight_acc="4000", bstat_cycles="100",
                     gate_flags="")
            rows.append(r)
    return rows


def test_schema3_bw_witnesses_never_average_serialized_cells():
    p, = build_summary(sample_rows(), "test")
    assert p["schema_version"] == 3
    assert p["host_load_gib_s_mean"] == 300
    assert p["h2d_req_s_mean"] == 200
    assert p["h2d_req_per_op_mean"] == pytest.approx(0.003)
    assert p["device_bw_wall_gib_s_mean"] == pytest.approx(23.4)
    assert p["device_hw_duty_mean"] == pytest.approx(0.99)
    assert p["device_bw_axi_mean_ns_mean"] == 130
    assert p["bstat_ar_stall_frac_mean"] == 0.02
    assert p["h2d_lat_req_per_op_mean"] == 0.25


def test_missing_measured_witness_never_falls_back_to_whole_cell():
    rows = sample_rows()
    for r in rows:
        r.update(h2d_req_per_op="", h2d_req_s="", h2d_per_op="0.8",
                 gate_flags="window_mismatch")
    p, = build_summary(rows, "test")
    assert math.isnan(p["h2d_req_per_op_mean"])
    assert math.isnan(p["h2d_lat_req_per_op_mean"])


def test_invalid_occupancy_does_not_poison_bandwidth():
    rows = sample_rows()
    for r in rows:
        r.update(bstat_inflight_underflow="1", gate_flags="inflight_underflow")
    p, = build_summary(rows, "test")
    assert p["bw_gib_s_mean"] == 23.5
    assert math.isnan(p["device_bw_axi_mean_ns_mean"])
