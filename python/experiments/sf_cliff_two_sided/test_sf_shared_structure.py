"""The pure half of plot_sf_shared_structure.py.

What is worth pinning here is the arithmetic that turns three crossings into a
verdict about SPR's directory. Everything else in that script is I/O over run
directories, which the run itself exercises.

No hardware, no run directories, no matplotlib import.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from plot_sf_shared_structure import (      # noqa: E402
    LLC_DATA_WAYS, RAMP, RAMP_MAX, WAY_MB, classify, fit, ramp, slope_envelope,
)


def test_way_arithmetic():
    # 2048 sets x 64 B = 131072 B = 0.125 MB per CHA. Every way count in the
    # verdict is this one constant, so it is worth an assertion of its own.
    assert abs(WAY_MB - 2048 * 64 / (1 << 20)) < 1e-12


def test_fit_recovers_a_known_line():
    pts = [(0.0, 26.0), (7.25, 26.0), (13.6, 26.0)]
    s, b = fit(pts)
    assert abs(s) < 1e-12 and abs(b - 26.0) < 1e-9
    # slope -1 exactly: the H-U prediction
    pts = [(0.0, 20.0), (5.0, 15.0), (10.0, 10.0)]
    s, b = fit(pts)
    assert abs(s + 1.0) < 1e-12


def test_fit_refuses_the_underdetermined_cases():
    assert fit([]) is None
    assert fit([(1.0, 2.0)]) is None
    # every point at the same prefill level: no slope exists, and returning 0
    # here would read as "hard partition" when the truth is "no data"
    assert fit([(3.0, 20.0), (3.0, 19.0), (3.0, 21.0)]) is None


def test_slope_envelope_brackets_the_point_estimate():
    xs = [0.0, 5.0, 10.0]
    lo = [19.9, 14.9, 9.9]
    hi = [20.1, 15.1, 10.1]
    s, _ = fit(list(zip(xs, [20.0, 15.0, 10.0])))
    env = slope_envelope(xs, lo, hi)
    assert env is not None
    assert env[0] <= s <= env[1]
    # the widest consistent lines are (hi at x=0, lo at x=max) and its mirror
    assert abs(env[0] - (-1.0 - 0.2 / 10.0 * 1.0)) < 0.05
    assert abs(env[1] - (-1.0 + 0.2 / 10.0 * 1.0)) < 0.05


def test_slope_envelope_is_a_point_when_there_is_no_spread():
    xs = [0.0, 5.0]
    env = slope_envelope(xs, [20.0, 15.0], [20.0, 15.0])
    assert env is not None and abs(env[0] - env[1]) < 1e-12


def test_verdict_bands():
    # the three hypotheses of spec section 5
    assert classify(0.0)[0].startswith("H-P")
    assert classify(-0.19)[0].startswith("H-P")
    assert classify(-1.0)[0].startswith("H-U")
    assert classify(-0.85)[0].startswith("H-U")
    # [Y19]'s Skylake-X answer was 2 floating ways; -2/15 = -0.133 lands in
    # H-P's band on this rig's 15 data ways, which is exactly why the spec
    # says H-P's verdict is a BOUND on F and not a proof of no sharing.
    lab, why = classify(-2.0 / LLC_DATA_WAYS)
    assert lab.startswith("H-P") and "bounds F" in why
    # a mid-band slope names F
    lab, _ = classify(-0.4)
    assert lab.startswith("H-F")
    assert f"{0.4 * LLC_DATA_WAYS:.1f}" in lab
    # a crossing that RISES with prefill is outside every model
    assert "OUTSIDE" in classify(+0.5)[0]


def test_ramp_is_monotone_and_capped():
    for n in range(2, RAMP_MAX + 1):
        cols = ramp(n)
        assert len(cols) == n
        assert len(set(cols)) == n          # no repeated step
        assert cols[0] == RAMP[0] and cols[-1] == RAMP[-1]
        # light -> dark: the ramp list is ordered, so the indices must be too
        idx = [RAMP.index(c) for c in cols]
        assert idx == sorted(idx)
    assert ramp(1) == [RAMP[len(RAMP) // 2]]
