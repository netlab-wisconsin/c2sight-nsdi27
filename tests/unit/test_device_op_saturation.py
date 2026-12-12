"""Independent coverage and instrument-contract checks for the supplement."""
from experiments.device_op_saturation import plan as P
from experiments.device_op_saturation import run_device_op_saturation as R


def test_four_paths_six_ops_and_new_port_evidence():
    cells = [P.complete_cell(c) for c in P.cells("paths")]
    assert len({c["case_id"] for c in cells}) == len(cells)
    for path in ("P1", "P2", "P3", "P4"):
        for op in P.OPS:
            selected = [c for c in cells if c["path"] == path and c["op"] == op]
            assert {c["ports"] for c in selected} == {1, 2}
            assert {c["rep"] for c in selected} == {1, 2, 3}
            assert sum(c["rung_mops"] > 0 and c["rep"] == 1 for c in selected) >= 4
            assert any(c["rung_mops"] == 0 for c in selected)
            if path in ("P1", "P3"):
                assert {c["placement"] for c in selected} == {"split", "shard"}


def test_commands_preserve_state_and_physical_target():
    for phase in ("smoke", "paths", "hdm"):
        for raw in P.cells(phase, 1):
            c = P.complete_cell(raw)
            cmd = P.command(c, "/tmp/cell.csv")
            assert "--device-bias" not in cmd
            assert ("--allow-device-hdm" in cmd) == c["path"].startswith("HDM")
            if P.is_holder(c["path"]):
                assert cmd[cmd.index("--loops") + 1] == "1"
                assert "--repeat-with-setup" in cmd
                assert "--imc" in cmd
            if c["placement"] == "shard":
                assert c["window_bytes"] == 2 << 20
            if c["path"] == "HDM_I":
                assert c["window_bytes"] > 64 << 20
                assert cmd[cmd.index("--setup") + 1] == (
                    "cold" if c["op"] == "mix_nc" else "cold_hdm")
            if "--p0-dir" in cmd:
                assert cmd[cmd.index("--setup") + 1] in ("none", "cold")
                assert cmd[cmd.index("--ports") + 1] == "2"
                assert "--repeat-with-setup" not in cmd


def held_fixture():
    c = next(P.complete_cell(c) for c in P.cells("paths", 1)
             if c["path"] == "P1" and c["op"] == "wr_owned" and c["ports"] == 2)
    count = P.expected_ops(c)
    n = dict(err=0, bstat_ok=1, bstat_ops_done=count, bstat_p1_aw_fire=count // 2,
             bstat_p0_aw_fire=count // 2, bstat_p0="engaged", hugetlb=1, node=1,
             target_hdm=0, d2h_bypass=0, src_placed_frac=1, src_placed=c["window_bytes"],
             imc_bracket="per_pass", imc_passes=50, host_flush_post="ok", hw_s=.1,
             rep_wall_s=1, bstat_p1_aw_stall_frac=.8, bstat_p0_aw_stall_frac=.8)
    return c, dict(issued_ops=count, completed_ops=count), n


def reduced(c, row, n):
    return R.reduce_cell(c, dict(row, notes=";".join(f"{k}={v}" for k, v in n.items())),
                         0, True, "", "raw.csv", "raw.log")


def test_plateau_is_valid_but_link_is_unavailable():
    c, row, n = held_fixture()
    r = reduced(c, row, n)
    assert r["valid"] == 1, r
    assert r["link_util_tx"] == r["link_util_rx"] == "NA"
    assert r["duty"] == .1
    assert r["p1_stall"] == .8


def test_failed_flush_missing_counts_and_wrong_path_reject_data():
    c, row, n = held_fixture()
    for key, value, gate in (("host_flush_post", "failed", "G_FLUSH"),
                             ("bstat_ops_done", 1, "G_BSTAT"),
                             ("src_placed_frac", .125, "G_PLACE"),
                             ("target_hdm", 1, "G_PA"),
                             ("d2h_bypass", 1, "G_PA")):
        r = reduced(c, row, dict(n, **{key: value}))
        assert r["valid"] == 0 and gate in r["gate"]
    r = reduced(c, dict(row, completed_ops=1), n)
    assert "G_OPS" in r["gate"]


def test_hdm_flush_is_device_cache_flush():
    c, row, n = held_fixture()
    c = dict(c, path="HDM_LS_M", op="rd_owned")
    n = dict(n, target_hdm=1, node=2, dev_flush_post="ok", host_flush_post="skipped",
             bstat_p1_ar_fire=row["completed_ops"] // 2,
             bstat_p0_ar_fire=row["completed_ops"] // 2)
    assert reduced(c, row, n)["valid"] == 1
    assert "G_FLUSH" in reduced(c, row, dict(n, dev_flush_post="failed"))["gate"]


def test_independent_clock_tolerance_does_not_hide_bad_frames():
    c, row, n = held_fixture()
    assert reduced(c, row, dict(n, hw_s=1.000012, rep_wall_s=1))["valid"] == 1
    assert "G_FRAME" in reduced(c, row, dict(n, hw_s=1.02, rep_wall_s=1))["gate"]


def test_mixed_hdm_uses_separate_read_write_channels_and_single_port_rulers():
    cells = [P.complete_cell(c) for c in P.cells("hdm", 1)]
    for c in cells:
        if c["op"] == "mix_nc":
            cmd = P.command(c, "out.csv")
            assert c["ports"] == 2
            assert cmd[cmd.index("--p0-dir") + 1] == "wr"
            # bw_run refuses --p0-dir with any placing setup, cold_hdm included.
            assert cmd[cmd.index("--setup") + 1] in ("none", "cold")
            for op in ("rd_nc", "wr_nc"):
                assert any(r["path"] == "HDM_I" and r["op"] == op and r["ports"] == 1
                           and r["rung_mops"] == c["rung_mops"] for r in cells)


def test_shutdown_tolerates_an_already_exited_actor():
    """ESRCH from a child that finished must not mask the real stop reason."""
    import os
    import signal
    import subprocess

    proc = subprocess.Popen(["true"], start_new_session=True)
    proc.wait()
    R.killpg(proc, signal.SIGTERM)  # must not raise ProcessLookupError
    alive = subprocess.Popen(["sleep", "30"], start_new_session=True)
    try:
        R.killpg(alive, signal.SIGKILL)
        assert alive.wait(timeout=10) != 0
    finally:
        if alive.poll() is None:
            os.killpg(alive.pid, signal.SIGKILL)
            alive.wait()
