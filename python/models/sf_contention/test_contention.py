#!/usr/bin/env python3
"""Self-check for the two transfer functions. No hardware, no data files.

The load-bearing claims of this model are two inversions and a fixed point, so
those are what get tested: each transfer function must round-trip, the fixed
point must actually solve its own equation, and the sensitivity ratio that the
whole 3-vs-3.8 argument rests on must come out of the definitions rather than
out of a hand-carried constant.

    python3 python/models/sf_contention/test_contention.py
"""

from __future__ import annotations

import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import contention as K  # noqa: E402

FAILS: list[str] = []


def check(name: str, ok: bool, detail: str = "") -> None:
    print(f"  [{'PASS' if ok else 'FAIL'}] {name}" + (f" — {detail}" if detail else ""))
    if not ok:
        FAILS.append(name)


def close(a: float, b: float, rel: float = 1e-9) -> bool:
    return abs(a - b) <= rel * max(1.0, abs(a), abs(b))


def main() -> int:
    T = 5.0
    N = 4096
    loop = K.DeviceLoop()

    print("passive detector")
    # round-trip over five decades of hazard
    worst = 0.0
    for e in (1e-4, 1e-3, 1e-2, 1e-1, 0.3):
        d = K.passive_drop(e, T)
        back = K.passive_invert(d, T, N)
        worst = max(worst, abs(back - e) / e)
    check("drop/invert round-trips", worst < 1e-9, f"worst rel err {worst:.2e}")
    check("zero hazard reads zero", K.passive_drop(0.0, T) == 0.0)
    check("saturation returns None, not 1.0",
          K.passive_invert(1.0, T, N) is None)
    check("a drop of 1 - 1/N is already saturated",
          K.passive_invert(1.0 - 1.0 / N, T, N) is None)
    # the 50 % threshold is ln2 / T by definition, not a typed-in 0.139
    e50 = K.passive_invert(0.5, T, N)
    check("50 % threshold == ln2/T", close(e50, math.log(2) / T),
          f"{e50:.6f} /s")
    floor = K.saturation_floor(T, N)
    check("saturation floor == ln(N)/T", close(floor, math.log(N) / T),
          f"{floor:.4f} /s")

    print("\nself-healing detector")
    worst = 0.0
    for e in (1e-3, 1.0, 10.0, 100.0, 500.0):
        f = loop.miss_frac(e)
        back = loop.invert(f)
        worst = max(worst, abs(back - e) / e)
    check("missfrac/invert round-trips", worst < 1e-7,
          f"worst rel err {worst:.2e}")
    # the fixed point must satisfy its own equation
    worst = 0.0
    for e in (1.0, 10.0, 100.0, 1000.0):
        f = loop.miss_frac(e)
        resid = abs(f - (-math.expm1(-e * loop.loop_period_s(f))))
        worst = max(worst, resid)
    check("fixed point satisfies f = 1-exp(-e*T(f))", worst < 1e-10,
          f"worst residual {worst:.2e}")
    check("miss fraction is monotone in hazard",
          all(loop.miss_frac(a) < loop.miss_frac(b)
              for a, b in zip([0.1, 1, 10, 100], [1, 10, 100, 1000])))
    check("miss fraction stays in [0,1]",
          0.0 <= loop.miss_frac(1e9) <= 1.0,
          f"f(1e9) = {loop.miss_frac(1e9):.6f}")
    # loop-slowdown feedback: present, positive, and bounded by T(1)/T(0)
    bound = loop.loop_period_s(1.0) / loop.loop_period_s(0.0)
    ratios = []
    for e in (1.0, 10.0, 100.0, 300.0):
        f = loop.miss_frac(e)
        f0 = loop.miss_frac_no_feedback(e)
        ratios.append(f / f0)
    check("loop feedback is >= 1 everywhere", all(r >= 1.0 - 1e-12 for r in ratios))
    check("loop feedback is bounded by T(1)/T(0)",
          all(r <= bound + 1e-9 for r in ratios),
          f"max {max(ratios):.3f} vs bound {bound:.3f}")

    print("\nthe sensitivity ratio the 3-vs-3.8 argument rests on")
    # 20 ns of extra mean latency == miss fraction 20/dt_miss
    e_lat = loop.threshold_hazard(20e-9 / loop.dt_miss_s)
    ratio = e_lat / e50
    check("device-latency threshold is ~600-700x the passive one",
          600 < ratio < 700, f"{ratio:.0f}x")
    window_ratio = T / loop.loop_period_s(0.0)
    check("integration windows differ by ~1e4",
          9e3 < window_ratio < 1.2e4, f"{window_ratio:.0f}x")
    check("threshold ratio is below the window ratio",
          ratio < window_ratio,
          "the self-healing detector is more sensitive per window, and only "
          "loses because its window is short")

    print("\ncontention book-keeping")
    c = K.contest(3.25, 0.0671, loop)
    check("device capacity share == 128/49152",
          close(c.device_capacity_share, (4096 / 32) / K.C_ENTRIES),
          f"{c.device_capacity_share:.4%}")
    check("allocation share is small at the cliff",
          c.device_alloc_share < 0.01, f"{c.device_alloc_share:.4%}")
    check("total alloc rate == e * C",
          close(c.total_alloc_hz, 0.0671 * K.C_ENTRIES))
    # footprint_for_share must invert the capacity share
    mb = K.footprint_for_share(c.device_capacity_share)
    check("footprint_for_share inverts the share",
          close(mb, 4096 * 64 / (1 << 20), rel=1e-9),
          f"{mb:.4f} MB vs 0.25 MB")
    check("100 % of the socket directory == 96 MB",
          close(K.footprint_for_share(1.0), 96.0),
          f"{K.footprint_for_share(1.0):.1f} MB")
    check("a zero-hazard contest allocates nothing",
          K.contest(1.0, 0.0, loop).device_alloc_hz == 0.0)

    print()
    if FAILS:
        print(f"FAILED: {len(FAILS)} check(s): {', '.join(FAILS)}")
        return 1
    print("ALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
