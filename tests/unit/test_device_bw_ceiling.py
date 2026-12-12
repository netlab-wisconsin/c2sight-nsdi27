"""Pin `device_bw_ceiling`'s frozen schema, its matrix and its two selftests.

This experiment has no C of its own: the actor is `bin/bw_run --actor device`
and everything else lives in the two Python programs. So what there is to pin
here is the CSV contract, the safety properties of the generated command lines,
and the fact that both programs' own selftests still pass.

WHY THE COMMAND-LINE CHECKS ARE IN A GATE AND NOT ONLY IN THE RUNNER. The
runner's `--selftest` is the detailed one, but it only runs when somebody types
it. `make check` runs this. The properties repeated here are the ones whose
violation is dangerous rather than merely wrong:

  no `hdm` token       a device request that carries target_hdm=1 against a
                       host-DRAM PA -- or the reverse -- wedges the DCOH, and
                       only a POWER CYCLE recovers it (CLAUDE.md).
  `--ports 2`          one port saturates the AXI interface at ~398 Mops/s.
                       A row that silently ran on one port would publish that
                       generator ceiling as the device's.
  rungs ascend         two-port write streams are new territory; the first
                       rung that misbehaves must be the smallest one.

pytest only. No numpy, no matplotlib, nothing compiled, nothing run against
hardware -- tests/unit must pass on a laptop with a fresh clone.
"""

import importlib.util
import pathlib
import shlex

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[2]
PKG = ROOT / "python/experiments/device_bw_ceiling"
RUNNER = PKG / "run_device_bw_ceiling.py"
REDUCER = PKG / "reduce_device_bw_ceiling.py"

# The frozen header, verbatim and in order. THIS LITERAL IS THE CONTRACT: the
# runner writes it and the reducer reads it, and a column inserted on one side
# only shifts every later field of a CSV that still parses and still looks
# plausible.
#
# schema 1, as built 2026-09-01. It differs from the design spec's §7 draft in
# four places, all recorded in the ds's revision note:
#   + wall_s, bstat_cycles      the per-port rate denominator, without which
#                               p1_mops/p0_mops cannot be recomputed
#   + the *_valid and *_fire columns on BOTH channels of BOTH ports, and
#     p1_mops/p0_mops           the mixed row needs the idle-vs-backpressure
#                               discriminator, and a read port's AW bank is a
#                               real zero rather than a missing key
#   + bstat_ok, identities_ok, p0_verdict, rc
#                               the gate inputs, kept beside the gate string so
#                               a row can be re-judged without the raw log
#   ~ rxc_ctrl is DERIVED       the CM box has 8 counters and the campaign asks
#                               for 8 events; VALID == PROT + CTRL supplies the
#                               ninth, and G_FLIT_ID checks that identity.
FROZEN = (
    "schema,row,op,hint,dir_p1,dir_p0,ports,rung_mops,rep,loops,window_bytes,"
    "hw_s,wall_s,completed_ops,achieved_mops,gbps,ach_over_cap,"
    "bstat_cycles,"
    "bstat_p1_ar_valid,bstat_p1_ar_fire,bstat_p1_ar_stall_frac,"
    "bstat_p1_aw_valid,bstat_p1_aw_fire,bstat_p1_aw_stall_frac,"
    "bstat_p0_ar_valid,bstat_p0_ar_fire,bstat_p0_ar_stall_frac,"
    "bstat_p0_aw_valid,bstat_p0_aw_fire,bstat_p0_aw_stall_frac,"
    "p1_mops,p0_mops,"
    "cm_clockticks,perf_wall_s,"
    "txc_valid,txc_prot,txc_ctrl,txc_nohdr,"
    "rxc_valid,rxc_prot,rxc_ctrl,rxc_nohdr,"
    "flits_per_op_tx,flits_per_op_rx,link_util_tx,link_util_rx,"
    "bstat_ok,identities_ok,p0_verdict,rc,gate"
).split(",")


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


@pytest.fixture(scope="module")
def run_mod():
    return _load(RUNNER, "dbc_run")


@pytest.fixture(scope="module")
def red_mod():
    return _load(REDUCER, "dbc_reduce")


# ---- the contract --------------------------------------------------------

def test_csv_schema_is_frozen(run_mod):
    assert run_mod.CSV_COLUMNS == FROZEN
    assert run_mod.SCHEMA == 1


def test_every_reducer_numeric_column_exists(run_mod, red_mod):
    for col in red_mod.NUMERIC:
        assert col in run_mod.CSV_COLUMNS, f"{col} is not a CSV column"


def test_the_two_programs_agree_on_the_op_set(run_mod, red_mod):
    assert set(red_mod.OP_IS_WRITE) == set(run_mod.OP_SPEC)
    for op, (d, _, p0, _, _, _ports) in run_mod.OP_SPEC.items():
        if p0 is None:
            assert red_mod.OP_IS_WRITE[op] == (d == "wr"), op
    # The mixed row is judged on the read direction: its port 1 is the reader,
    # and the H2D (TxC) flits are the ones that carry read data.
    assert red_mod.OP_IS_WRITE["mix_nc"] is False


# ---- the dangerous properties -------------------------------------------

def test_no_command_line_can_reach_the_hdm(run_mod):
    """target_hdm on the wrong PA wedges the DCOH until a power cycle."""
    for row in run_mod.ROW_ORDER:
        for op in run_mod.OP_ORDER:
            cmd = run_mod.build_cmd(row, op, 0, 10)
            joined = shlex.join(cmd)
            assert "hdm" not in joined, joined
            assert "--allow-device-hdm" not in cmd
            assert "--device-bias" not in cmd
            assert cmd[cmd.index("--target") + 1].startswith("dram:")


def test_port_count_is_two_except_for_the_two_rulers(run_mod):
    """One port caps at ~398 Mops/s. A row that silently ran on one port would
    publish that generator ceiling as the device's -- so the only single-port
    rows are the two named `_1p`, which exist to BE that ruler."""
    for row in run_mod.ROW_ORDER:
        for op in run_mod.OP_ORDER:
            cmd = run_mod.build_cmd(row, op, 0, 10)
            want = "1" if op.endswith("_1p") else "2"
            assert cmd[cmd.index("--ports") + 1] == want, op
    assert {o for o in run_mod.OP_ORDER if o.endswith("_1p")} == {
        "rd_nc_1p", "wr_nc_1p"}


def test_the_mixed_row_is_ruled_by_the_single_port_rows(run_mod, red_mod):
    """Against a TWO-port row's per-port rate the mixed writer reads 1.34x
    'solo' -- a 33 % loss reported as a gain. Pinned here because the wrong
    ruler produces a plausible number and no error."""
    rd1 = {"p1_mops": 398, "p0_mops": 0}
    wr1 = {"p1_mops": 398, "p0_mops": 0}
    wr2 = {"p1_mops": 199, "p0_mops": 199}
    mixed = {"p1_mops": 265, "p0_mops": 265, "p1_stall": 0.3, "p0_stall": 0.3}
    assert "write: LOSES" in red_mod.mix_verdict(mixed, rd1, wr1)
    assert "write: unaffected" in red_mod.mix_verdict(mixed, rd1, wr2)


def test_paced_rungs_ascend_and_unpaced_runs_last(run_mod):
    cells = run_mod.plan(run_mod.ROW_ORDER, run_mod.OP_ORDER, 1)
    for row in run_mod.ROW_ORDER:
        for op in run_mod.OP_ORDER:
            rungs = [c["rung"] for c in cells
                     if c["row"] == row and c["op"] == op]
            assert rungs[-1] == 0, (row, op, rungs)
            assert rungs[:-1] == sorted(rungs[:-1]), (row, op, rungs)


def test_reps_are_the_outermost_loop(run_mod):
    """Drift must land BETWEEN repetitions, not between the ops compared."""
    reps = [c["rep"] for c in run_mod.plan(run_mod.ROW_ORDER,
                                           run_mod.OP_ORDER, 3)]
    assert reps == sorted(reps)


def test_only_the_mixed_row_carries_p0_dir(run_mod):
    for op in run_mod.OP_ORDER:
        cmd = run_mod.build_cmd("s1dram", op, 0, 10)
        assert ("--p0-dir" in cmd) == (op == "mix_nc"), op


# ---- the instrument ------------------------------------------------------

def test_exactly_eight_cxlcm_events(run_mod):
    """The box has 8 counters. A ninth event makes perf multiplex and every
    value comes back time-scaled, silently."""
    assert len(run_mod.CXLCM_EVENTS) == 8
    assert len({e for _, e in run_mod.CXLCM_EVENTS}) == 8
    pp = run_mod.perf_prefix("/tmp/x")
    assert pp.count("-e") == 8
    assert pp[-1] == "--"
    assert "-a" in pp


def test_link_constant(run_mod):
    """68 B flit, 32 GT/s x16, 128b/130b."""
    assert abs(run_mod.F_LINK - 926.7e6) / 926.7e6 < 0.01
    assert run_mod.INTERFACE_GBPS == pytest.approx(51.2)


def test_loops_are_budgeted_at_the_ceiling_not_the_rung(run_mod):
    """A write cell paced above its ~398 Mops/s path would otherwise be handed
    twice the loops it needs and run for six seconds instead of three."""
    assert run_mod.loops_for(796, 400.0) == run_mod.loops_for(400, 400.0)
    assert run_mod.loops_for(100, 800.0) < run_mod.loops_for(796, 800.0)
    assert run_mod.loops_for(1, 800.0) >= 1


def test_absent_notes_keys_stay_absent(run_mod):
    """bw_run prints a channel's counters only when that channel offered. The
    parser must not invent a 0 the caller cannot distinguish from a real one."""
    n = run_mod.parse_notes(run_mod.SAMPLE_NOTES)
    assert "bstat_p0_ar_valid" not in n
    assert n["bstat_p0_aw_fire"] == "1199570944"


def test_not_counted_is_none_not_zero(run_mod):
    """0 is what a FROZEN uncore reads; the two need different verdicts."""
    p = run_mod.parse_perf("1;;ev;2;100.00;;\n<not counted>;;ev2;2;0.00;;\n")
    assert p["ev"] == 1.0
    assert p["ev2"] is None


# ---- the verdicts --------------------------------------------------------

def test_a_ladder_that_never_saturates_is_a_bound(red_mod):
    g = [red_mod._cell(rung_mops=100, achieved_mops=100),
         red_mod._cell(rung_mops=200, achieved_mops=200),
         red_mod._cell(rung_mops=0, achieved_mops=796)]
    assert red_mod.ceiling_of(g)["kind"] == "bound"


def test_the_middle_util_band_refuses_to_decide(red_mod):
    assert "UNDECIDABLE" in red_mod.q1_verdict({"link_util_tx": 0.90})
    assert "LINK IS CO-LIMITING" in red_mod.q1_verdict({"link_util_tx": 0.98})
    assert "INTERFACE IS THE ONLY LIMIT" in red_mod.q1_verdict(
        {"link_util_tx": 0.60})


def test_a_mixed_port_short_without_stall_is_the_barrier(red_mod):
    """The batch retires only when both engines finish, so a port that ends
    early idles. That is not the other direction's fault."""
    rd = {"p1_mops": 398, "p0_mops": 0}
    wr = {"p1_mops": 398, "p0_mops": 0}
    v = red_mod.mix_verdict({"p1_mops": 200, "p0_mops": 390,
                             "p1_stall": 0.0, "p0_stall": 0.0}, rd, wr)
    assert "BATCH BARRIER" in v
    v = red_mod.mix_verdict({"p1_mops": 264, "p0_mops": 264,
                             "p1_stall": 0.22, "p0_stall": 0.25}, rd, wr)
    assert "LOSES" in v


# ---- both programs' own selftests ---------------------------------------

def test_runner_selftest(run_mod):
    assert run_mod.selftest() == 0


def test_reducer_selftest(red_mod):
    assert red_mod.selftest() == 0
