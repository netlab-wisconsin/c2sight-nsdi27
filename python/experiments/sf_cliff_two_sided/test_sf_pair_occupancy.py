"""sf_pair_occupancy: the (slice, set) arithmetic behind spec 2026-09-11 rev 4.

The contiguous case is the mechanism the rev-4 page change removes; the
scattered case is what --host-page 4k is expected to give. Both use the
measured SNC-off map (doc/closed_issues/cha_hash_verify/, the table in
doc/opened_issues/spr_pa_mapping_and_llc_sf_sharing.md §7.3).
"""

import os
import sys

import pytest

np = pytest.importorskip("numpy")

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import sf_pair_occupancy as S  # noqa: E402

DELTA = {6: 1, 7: 2, 8: 20, 9: 8, 10: 1, 11: 18, 12: 13, 13: 6, 14: 1, 15: 2,
         16: 13, 17: 27, 18: 1, 19: 14, 20: 3, 21: 10, 22: 15, 23: 14, 24: 3,
         25: 25, 26: 15, 27: 13, 28: 3, 29: 10}
HIDELTA = {30: 5, 31: 14, 32: 9, 33: 3, 34: 6, 35: 7, 36: 13, 37: 14}
MIB = 1 << 20


def _map(tmp_path):
    p = tmp_path / "addr_map.txt"
    p.write_text("c0 0\nset_lo 6\nset_hi 16\n"
                 + "".join("delta %d %d\n" % kv for kv in DELTA.items())
                 + "".join("hidelta %d %d\n" % kv for kv in HIDELTA.items()))
    return S.load_map(str(p))


def test_the_map_reproduces_the_measured_window_base(tmp_path):
    # addr_map.txt of the SNC-off run: base_pa 0x2180000000 homes to slice 9.
    assert int(S.cha_of([0x2180000000], _map(tmp_path))[0]) == 9


def test_contiguous_2m_pages_crowd_half_the_pairs(tmp_path):
    m = _map(tmp_path)
    page = 2 * MIB
    virt = np.arange(64, dtype=np.uint64) * np.uint64(page)
    phys = np.uint64(5 << 30) + virt          # one ascending run
    pt = S.page_table(virt, phys, np.full(64, page, dtype=np.uint64))
    for w, lines in ((int(1.5 * MIB), 24), (int(1.75 * MIB), 28), (2 * MIB, 32)):
        r = S.occupancy(S.prefix_pas(pt, 32, 4 * MIB, w), m, 32, 25, 16)
        assert r["pairs_used"] == 32768           # half of 32 x 2048
        assert r["lines_per_pair_max"] == lines
        assert r["l2_over_frac"] == 0.0           # one page covers every L2 set evenly
    assert S.occupancy(S.prefix_pas(pt, 32, 4 * MIB, int(1.75 * MIB)), m, 32,
                       25, 16)["over_ways_frac"] > 0.1


def test_scattered_4k_pages_use_every_pair_and_pay_l2_colouring(tmp_path):
    m = _map(tmp_path)
    rng = np.random.default_rng(1)
    npg = 32 * 4 * MIB // 4096
    frames = rng.choice(np.arange(1 << 20, dtype=np.uint64), npg, replace=False)
    virt = np.arange(npg, dtype=np.uint64) * np.uint64(4096)
    phys = np.uint64(5 << 30) + frames * np.uint64(4096)
    pt = S.page_table(virt, phys, np.full(npg, 4096, dtype=np.uint64))
    r = S.occupancy(S.prefix_pas(pt, 32, 4 * MIB, int(1.75 * MIB)), m, 32, 25, 16)
    assert r["pairs_used"] > 0.99 * 65536
    assert abs(r["lines_per_pair_mean"] - 14.0) < 0.5
    assert r["over_ways_frac"] < 0.01
    assert r["l2_over_frac"] > 0.01               # the price of 4 KiB pages


def test_a_page_table_with_a_hole_is_refused():
    # pages 0 and 2 of a 3-page buffer: page 1 has no PA
    with pytest.raises(SystemExit):
        S.page_table(np.array([0, 8192], dtype=np.uint64),
                     np.array([1 << 30, (1 << 30) + 8192], dtype=np.uint64),
                     np.array([4096, 4096], dtype=np.uint64))
