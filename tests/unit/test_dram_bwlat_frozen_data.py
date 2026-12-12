"""Task 0 of the 2026-08-31 Path2/Path4 plan: pin the 2026-08-28 `dram_bwlat`
frozen figure data so the successor experiment cannot overwrite it.

The successor (`dram_rw_bwlat`) writes into
`doc/writing/plots/mod_imc/{path2,path4}/data/`.  Its extractor must never
touch the four files this test pins, nor the `dram_bwlat_*` figure artifacts.

If a checksum here fails, do NOT update the constant: find out what wrote to a
frozen campaign's `data/` directory.  Re-freezing is a manual promotion the user
performs, and it comes with a new provenance record.
"""

import hashlib
import pathlib

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
DATA = REPO / "doc" / "writing" / "plots" / "mod_imc" / "data"

# sha256 as frozen on 2026-08-31, campaign log/dram_bwlat/formal_20260828_053332/
FROZEN = {
    "ceilings_dram_bwlat.csv": "4c83d3e30777447f62fa543506bdb308ab3a87c058cefc9b062d8d21573df83f",
    "points_dram_bwlat.csv": "3c7f93136cb136e596ce059be80f41f89f14d2c88c8ee6745e03ea0da8b3089c",
    "summary_dram_bwlat.csv": "a7b5b329c3baf691c27714f37182bf3014f01f511901a1ca3a0d6c391bab4895",
    "provenance.json": "4a36552dd1d12bbba221dba5e34b47c552bd1db71b072ae5f3542bafc35bf5b4",
}

# The successor owns these, and only these, inside the shared figure directory.
SUCCESSOR_DIRS = ("path2", "path4")


@pytest.mark.parametrize("name,want", sorted(FROZEN.items()))
def test_frozen_file_unchanged(name, want):
    p = DATA / name
    assert p.is_file(), f"{p} is missing — the 2026-08-28 campaign's frozen data must stay"
    got = hashlib.sha256(p.read_bytes()).hexdigest()
    assert got == want, (
        f"{name} changed.\n  frozen {want}\n  found  {got}\n"
        "The successor experiment must write to path2/data or path4/data, "
        "never to the shared data/ directory."
    )


def test_successor_writes_to_its_own_subdirectory():
    """A successor data file placed in the shared data/ dir is the bug this catches."""
    stray = sorted(
        p.name
        for p in DATA.glob("*")
        if p.is_file() and ("path2" in p.name or "path4" in p.name or "rw" in p.name)
    )
    assert stray == [], (
        f"Path2/Path4 files found in the frozen shared data/ dir: {stray}. "
        f"They belong in {'/'.join(SUCCESSOR_DIRS)}/data/."
    )


def test_frozen_dir_holds_exactly_the_pinned_files():
    present = sorted(p.name for p in DATA.iterdir() if p.is_file())
    assert present == sorted(FROZEN), (
        f"the frozen data/ directory gained or lost a file: {present}"
    )
