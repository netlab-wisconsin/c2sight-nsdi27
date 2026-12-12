"""Unit test for python/lib/run_samples.py — the reader for a run's samples.

No hardware, no root, no log/ directory: the test BUILDS a run directory in a
tmp_path with hand-written artifacts, so it pins the file formats rather than
whatever happens to be on this box today.

The property under test is the one the artifacts exist for: a percentile
nobody computed at run time must come back afterwards, and it must agree with
what the run itself would have printed.  So the histogram case asserts the
nearest-rank rule plat_stats.c uses (floor(q*(n-1)+0.5), 0-based), not merely
"a plausible number".

The rest pin failures that are silent when broken:
  - samples.txt moved from raw/ to raw_data/ mid-development, and a reader
    that knows only one of them returns [] instead of raising;
  - the manifest key `samples` collides with host_bw_lat_probe's --samples
    option, so runs on disk carry an integer where the sink wrote "on" -- that
    must read as "unknown", never as "off";
  - a vector must come back in MEASUREMENT ORDER, which is the only thing the
    histogram cannot give back.
"""
import json
import os
import struct
import sys

import pytest

sys.path.insert(0, os.path.join(
    os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))),
    "python"))
from lib.run_samples import Run          # noqa: E402


def nearest_rank(values, q):
    """plat_stats.c's rule, re-implemented here so the test does not trust
    the module it is testing."""
    s = sorted(values)
    return s[int(q * (len(s) - 1) + 0.5)]


def write_hist(path, values, label="c0.t.rep0 pass=co_run", src="dist_q_u64"):
    """One exact (unit=1) record, the shape plat_samples.c writes for
    clustered latency data."""
    lo, hi = min(values), max(values)
    bins = {}
    for v in values:
        bins[v - lo] = bins.get(v - lo, 0) + 1
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write("# plat_samples v1\n")
        f.write("R seq=0 n=%d unit=1 min=%d max=%d type=u64 src=%s label=%s\n"
                % (len(values), lo, hi, src, label))
        f.write("H " + " ".join("%d:%d" % (k, bins[k])
                                for k in sorted(bins)) + "\n")
        f.write("# end records=1 bytes=0 dropped=0\n")


def write_vec(dirpath, name, values, label="c0.t.rep0 pass=co_run"):
    os.makedirs(dirpath, exist_ok=True)
    width = 4 if max(values) <= 0xffffffff else 8
    with open(os.path.join(dirpath, "%s.u%d" % (name, width * 8)), "wb") as f:
        f.write(b"".join(struct.pack("<I" if width == 4 else "<Q", v)
                         for v in values))
    with open(os.path.join(dirpath, "index.txt"), "a") as f:
        f.write("V seq=0 name=%s n=%d width=%d min=%d max=%d label=%s\n"
                % (name, len(values), width, min(values), max(values), label))


@pytest.fixture
def run(tmp_path):
    d = tmp_path / "arun"
    d.mkdir()
    (d / "manifest.json").write_text(json.dumps({
        "sample_capture": "on", "sample_capture_raw": "on",
        "samples_dropped": 0, "samples_raw_dropped": 0,
        "tsc_per_ns": 2.0, "victim_hops": 512}))
    return d


def test_recovers_a_percentile_nobody_asked_for(run):
    # Clustered with a tail -- the shape the sink was written for.
    vals = [8600 + (i % 37) + (4000 if i % 500 == 0 else 0) for i in range(5000)]
    write_hist(str(run / "raw_data" / "samples.txt"), vals)
    h = Run(str(run)).hists()[0]
    assert h.n == 5000 and h.unit == 1 and h.type == "u64"
    for q in (0.25, 0.50, 0.75, 0.95, 0.99):
        assert h.percentile(q) == nearest_rank(vals, q)
    assert h.mean() == pytest.approx(sum(vals) / len(vals))
    cdf = h.cdf()
    assert cdf[-1][1] == pytest.approx(1.0)
    assert all(b >= a for (_, a), (_, b) in zip(cdf, cdf[1:]))


def test_hists_finds_samples_txt_in_either_directory(run):
    # The pre-rename home. A reader that knows only raw_data/ returns [] here,
    # which looks exactly like "this run kept nothing".
    write_hist(str(run / "raw" / "samples.txt"), [10, 11, 12, 12, 13])
    assert len(Run(str(run)).hists()) == 1
    # With both present, raw_data/ wins -- it is the current writer.
    write_hist(str(run / "raw_data" / "samples.txt"), [20, 21, 22],
               label="newer")
    assert Run(str(run)).hists()[0].label == "newer"


def test_hist_filters(run):
    p = str(run / "raw_data" / "samples.txt")
    write_hist(p, [1, 2, 3], label="c0 pass=co_run", src="dist_q_u64")
    with open(p, "a") as f:
        f.write("R seq=1 n=3 unit=1 min=1 max=3 type=u64 src=dist_u64 "
                "label=c1 pass=recovery\n")
        f.write("H 0:1 1:1 2:1\n")
    r = Run(str(run))
    assert len(r.hists()) == 2
    assert len(r.hists(src="dist_u64")) == 1
    assert len(r.hists(label="co_run")) == 1


def test_vector_round_trips_in_order(run):
    vals = [1700 + (i * 7919) % 900 for i in range(300)]
    assert vals != sorted(vals)           # the whole point of the raw dump
    write_vec(str(run / "raw_datadir"), "c0.t.rep0.co_run", vals)
    r = Run(str(run))
    assert r.index()["c0.t.rep0.co_run"].width == 4
    assert list(r.vector("c0.t.rep0.co_run")) == vals
    ns = r.ns_per_hop(r.vector("c0.t.rep0.co_run"))
    assert list(ns)[:3] == [v / 2.0 / 512 for v in vals[:3]]


def test_vector_widens_rather_than_wrapping(run):
    vals = [1000, 2000, 5_000_000_000]
    write_vec(str(run / "raw_datadir"), "wide", vals)
    r = Run(str(run))
    assert r.index()["wide"].width == 8
    assert list(r.vector("wide")) == vals


def test_missing_artifacts_are_honest(run):
    r = Run(str(run))
    assert r.hists() == [] and r.hist_path() is None
    assert r.index() == {}
    with pytest.raises(KeyError):
        r.vector("nope")                  # never a silent empty array


def test_collided_manifest_key_reads_as_unknown_not_off(run):
    # What every run taken before the rename carries: dump_opts overwrote the
    # sink's "on" with --samples' integer.
    (run / "manifest.json").write_text(json.dumps({
        "samples": 16000, "samples_raw": "on",
        "tsc_per_ns": 2.0, "victim_hops": 512}))
    cap, raw, dropped = Run(str(run)).kept_samples()
    assert cap == "unknown:key-collision"
    assert raw == "on"
    assert dropped == (0, 0)


def test_current_manifest_key_reads_straight_through(run):
    cap, raw, dropped = Run(str(run)).kept_samples()
    assert (cap, raw, dropped) == ("on", "on", (0, 0))


def test_hbl_cells_follows_the_serpentine_sweep(run):
    """The join that makes raw_datadir usable at all.

    result.csv has no column naming the cell, so a vector is paired to a row
    by reconstructing the sweep order -- and that order alternates direction
    per repetition so drift shows up between repetitions instead of as a slope
    along x. A reader that assumed every repetition ascends would mis-pair
    EVERY even one, handing the 0 rung the unpaced rung's samples: wrong by
    30 ns here, and wrong quietly. The expected tags below were read off
    log/path1_bw_lat/levels_xcore_20260820_1719 on 2026-08-20.
    """
    (run / "manifest.json").write_text(json.dumps({
        "sample_capture": "on", "sample_capture_raw": "on",
        "targets": "0,25,75,150,unpaced", "reps": 3,
        "tsc_per_ns": 2.0, "victim_hops": 512}))
    c = Run(str(run)).hbl_cells()
    assert len(c) == 15
    # rep 1 ascends
    assert c[(1, "0.000")] == "c1.t.rep1"
    assert c[(1, "150.000")] == "c4.t.rep1"
    assert c[(1, "-1.000")] == "c5.unpaced.rep1"
    # rep 2 DESCENDS -- the case a naive reader gets backwards
    assert c[(2, "-1.000")] == "c6.unpaced.rep2"
    assert c[(2, "150.000")] == "c7.t.rep2"
    assert c[(2, "0.000")] == "c10.t.rep2"
    # rep 3 ascends again
    assert c[(3, "0.000")] == "c11.t.rep3"
    assert c[(3, "-1.000")] == "c15.unpaced.rep3"


def test_hbl_p50_reproduces_the_probes_own_arithmetic(run):
    """Not median-then-convert: the probe truncates TWICE.

    host_bw_lat_probe computes p50 as host_tsc_to_ns(tick_median) / hops, and
    host_tsc_to_ns returns uint64_t -- so the tick median becomes whole
    NANOSECONDS before the division. On a 512-hop sample that is up to
    1/512 = 0.00195 ns, which is exactly enough to push a CORRECT join past a
    bound derived from the CSV's print width alone. A join check that then
    loosens its bound to fit would also accept a real off-by-one-rung pairing,
    so the arithmetic has to match instead.
    """
    (run / "manifest.json").write_text(json.dumps({
        "sample_capture": "on", "sample_capture_raw": "on",
        "tsc_per_ns": 2.0, "victim_hops": 512}))
    r = Run(str(run))
    # tick median 1001 -> 1001/2.0 = 500.5 ns -> TRUNCATED to 500 -> /512
    ticks = [999, 1000, 1001, 1002, 1003]
    assert r.hbl_p50_as_printed(ticks) == 500 / 512
    # the naive route keeps the half-ns and disagrees, which is the point
    naive = 1001 / 2.0 / 512
    assert naive != r.hbl_p50_as_printed(ticks)
    assert abs(naive - r.hbl_p50_as_printed(ticks)) == pytest.approx(0.5 / 512)
    # unsorted input must give the same answer as sorted
    assert r.hbl_p50_as_printed([1003, 999, 1002, 1000, 1001]) == 500 / 512


def test_hbl_pass_fetches_the_right_vector(run):
    (run / "manifest.json").write_text(json.dumps({
        "sample_capture": "on", "sample_capture_raw": "on",
        "targets": "0,150", "reps": 2,
        "tsc_per_ns": 2.0, "victim_hops": 512}))
    write_vec(str(run / "raw_datadir"), "c3.t.rep2.co_run", [11, 12, 13])
    write_vec(str(run / "raw_datadir"), "c3.t.rep2.solo_before", [90, 91])
    r = Run(str(run))
    assert r.hbl_cells()[(2, "150.000")] == "c3.t.rep2"
    # a numeric target is accepted as well as the CSV's string, and co_run is
    # the default because it is the window the figure plots
    assert list(r.hbl_pass(2, 150.0)) == [11, 12, 13]
    assert list(r.hbl_pass("2", "150.000")) == [11, 12, 13]
    assert list(r.hbl_pass(2, 150.0, "solo_before")) == [90, 91]
