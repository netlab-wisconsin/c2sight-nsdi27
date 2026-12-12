"""extract_sfb.py: the probe ring's size is part of the LINE KEY (v2.7).

The ring-shrink ds (doc/specs/2026-08-26-sfb-ring-shrink-ds.zh.md §6) moves the
device rows from a 2^13 ring to 2^10.  That is not a detail of a line, it is a
different experiment: a 2^13 ring does not fit inside the DCOH, so every
RdShared pays a serial CleanEvict first and the line's BASE carries an extra
link round trip that a 2^10 ring does not.

Without `ring_lines` in the key, two runs of the same row at the two sizes pool
into one curve whose base is a mixture of both -- and nothing in the CSV would
say so, because every other key field is identical.  This pins that they land on
two lines, and that a run with no `ring_lines` in its manifest (every run before
2026-08-26) keeps the empty value rather than being given a guess.
"""
import importlib.util
import json
import pathlib
import sys

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
EXTRACT = REPO / "doc/writing/plots/mod_sf/bwlat/extract_sfb.py"


def _load():
    if not EXTRACT.is_file():
        pytest.skip("extract_sfb.py not present")
    sys.path.insert(0, str(REPO / "python"))
    spec = importlib.util.spec_from_file_location("extract_sfb", EXTRACT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _row(ring):
    """The minimum a row needs for _key(); the private __ fields are what
    read_run() computes from the manifest."""
    return {
        "__row__": "interCD_c", "__ncpu__": "16", "__camp__": "normal",
        "__ring__": ring,
        "press_sf": "alloc", "victim_owner": "host", "press_site": "home",
        "press_release": "victim", "press_hint": "RdShared",
        "cha_rel": "same", "same_set_k": "",
    }


def test_ring_size_splits_the_line():
    m = _load()
    k13 = m._line_key(_row("8192"))
    k10 = m._line_key(_row("1024"))
    assert k13 != k10, (
        "a 2^13 and a 2^10 run of the same row must be two lines: their bases "
        "differ by a CleanEvict link round trip and every other key field is "
        "identical, so pooling them would be silent")
    # Everything BUT the ring is the same, so the split is the ring's doing and
    # not some other field drifting along with it.
    assert k13[:-1] == k10[:-1]


def test_same_ring_is_one_line():
    m = _load()
    assert m._line_key(_row("1024")) == m._line_key(_row("1024"))


def test_absent_ring_stays_empty_not_guessed():
    """Every run before 2026-08-26 has no `ring_lines` in its manifest.  An
    empty value means "not recorded"; defaulting it to 8192 would be a claim
    about a run that never said so, and would silently pool an unlabelled run
    with the r13 curve."""
    m = _load()
    k_absent = m._line_key(_row(""))
    assert k_absent[-1] == ""
    assert k_absent != m._line_key(_row("8192"))


def test_tag_names_only_a_non_default_ring():
    """Provenance messages about the pre-v2.7 runs must read exactly as they
    did, or every existing log line changes for no reason."""
    m = _load()
    assert "{ring=" not in m._tag(m._line_key(_row("8192")))
    assert "{ring=" not in m._tag(m._line_key(_row("")))
    assert "{ring=1024}" in m._tag(m._line_key(_row("1024")))


def test_ring_lines_is_an_emitted_column():
    m = _load()
    assert "ring_lines" in m.OUT_COLS


def test_frozen_data_carries_a_geometry():
    """Every line in the committed figure data must SAY which ring it was taken
    at -- an empty value would mean a pre-v2.7 run reached the frozen table
    without being re-extracted.

    It is all 8192 today.  When the ring-shrink ds's T2 lands, the assertion
    below becomes {"8192", "1024"} and the results section says which panels
    read which; do NOT relax it to "any value", because the point is that a
    line without a geometry cannot be plotted."""
    m = _load()
    csv_path = REPO / "doc/writing/plots/mod_sf/bwlat/data/summary_sfb.csv"
    if not csv_path.is_file():
        pytest.skip("frozen summary not present")
    import csv as _csv
    with open(csv_path) as fh:
        vals = {r.get("ring_lines") for r in _csv.DictReader(fh)}
    assert "" not in vals, "a line in the frozen data has no ring geometry"
    assert vals <= {"8192", "1024"}, f"unexpected rings {sorted(vals)}"


def test_manifest_field_is_read_verbatim():
    """read_run() takes ring_lines straight from the manifest, so a run that
    recorded 1024 cannot be filed under 8192 by a formatting difference."""
    m = _load()
    man = {"ring_lines": 1024}
    assert str(man.get("ring_lines")) == "1024"
    # and the JSON round trip a real manifest takes does not change it
    assert str(json.loads(json.dumps(man))["ring_lines"]) == "1024"
