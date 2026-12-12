"""test_plot_sfb_mix -- the additive prediction's arithmetic (mixture-line ds §2).

The prediction is a MODEL drawn on the same axes as three measurements, so the
two things that must not be got wrong are (a) it never extrapolates past
either pure curve, and (b) it reads each mixture point's split from that
point's own achieved rates rather than from the commanded r.
"""
import importlib.util
import os

_HERE = os.path.dirname(os.path.abspath(__file__))
_PLOT = os.path.join(_HERE, "plot_sfb.py")
_spec = importlib.util.spec_from_file_location("plot_sfb", _PLOT)
plot_sfb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(plot_sfb)


def _pt(rung, bps, p50, owner, release, rel="same", **kw):
    d = dict(row="intraC", sf="alloc", owner=owner, site="home",
             release=release, campaign="normal", rel=rel, k=None,
             rung=rung, bps=bps, p50=p50, p25=None, p75=None, g1=1.0,
             n=100, ncpu="16", hint="", bps_host=None, bps_dev=None,
             mix_r=None)
    d.update(kw)
    return d


def _groups():
    # pure host: 0 -> 1.07 -> 2.68 GB/s, delta 0 / +18 / +79
    host = [_pt(0, 0.0, 66.7, "host", "victim"),
            _pt(1, 1.07e9, 84.7, "host", "victim"),
            _pt(2, 2.68e9, 145.7, "host", "victim")]
    # pure device: 0 -> 1.6 -> 3.2 GB/s, delta 0 / -3 / -5
    dev = [_pt(0, 0.0, 62.9, "dev", "cleanevict"),
           _pt(1, 1.6e9, 59.9, "dev", "cleanevict"),
           _pt(2, 3.2e9, 57.9, "dev", "cleanevict")]
    return {("host", "same", "victim"): host,
            ("dev", "same", "cleanevict"): dev}


def test_the_split_comes_from_the_points_own_rates():
    g = _groups()
    mix = [_pt(1, 2.14e9, 90.0, "mix", "victim",
               bps_host=1.07e9, bps_dev=1.07e9, mix_r=0.5)]
    xs, ys, skipped = plot_sfb.additive_prediction(g, "same", mix)
    assert skipped == 0
    # host delta at 1.07 GB/s = +18.0; device delta at 1.07 GB/s is
    # interpolated between 0 and -3.0 at 1.6 -> -2.0062...
    assert abs(xs[0] - 2.14) < 1e-9
    assert abs(ys[0] - (18.0 + (-3.0) * 1.07 / 1.6)) < 1e-6


def test_it_never_extrapolates():
    """A mixture point whose device half is past the pure device line's top
    rung gets NO prediction: continuing that curve's last slope would be a
    claim about a load nobody drove (ds §10 item 4)."""
    g = _groups()
    mix = [_pt(1, 8.0e9, 200.0, "mix", "victim",
               bps_host=1.07e9, bps_dev=6.93e9, mix_r=0.5)]
    xs, ys, skipped = plot_sfb.additive_prediction(g, "same", mix)
    assert xs == [] and ys == [] and skipped == 1


def test_a_missing_pure_line_is_no_prediction_not_a_weak_one():
    g = _groups()
    del g[("dev", "same", "cleanevict")]
    mix = [_pt(1, 2.14e9, 90.0, "mix", "victim",
               bps_host=1.07e9, bps_dev=1.07e9, mix_r=0.5)]
    xs, ys, skipped = plot_sfb.additive_prediction(g, "same", mix)
    assert xs is None and ys is None and skipped == 1


def test_an_unwitnessed_twin_is_not_a_term_of_the_model():
    """`victim?` is a DIFFERENT construction (G14 could not witness it).  Two
    host keys at one cha_rel must give no prediction rather than a guess."""
    g = _groups()
    g[("host", "same", "victim?")] = [_pt(0, 0.0, 66.7, "host", "victim?"),
                                      _pt(1, 1.07e9, 99.0, "host", "victim?")]
    mix = [_pt(1, 2.14e9, 90.0, "mix", "victim",
               bps_host=1.07e9, bps_dev=1.07e9, mix_r=0.5)]
    xs, ys, _ = plot_sfb.additive_prediction(g, "same", mix)
    assert xs is not None, "the `victim?` twin must be skipped, not counted"
    assert abs(ys[0] - (18.0 + (-3.0) * 1.07 / 1.6)) < 1e-6


def test_the_commanded_r_is_the_fallback_when_the_split_is_absent():
    """A schema-5 row has no split columns.  The model then divides the total
    by the commanded r -- and the run's own G-M2 is what makes that legal."""
    g = _groups()
    mix = [_pt(1, 2.14e9, 90.0, "mix", "victim", mix_r=0.5)]
    xs, ys, skipped = plot_sfb.additive_prediction(g, "same", mix)
    assert skipped == 0 and abs(xs[0] - 2.14) < 1e-9
