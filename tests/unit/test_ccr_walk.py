"""Run the compiled address-family and prepared-driver seam tests."""
import pathlib
import subprocess

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]


@pytest.mark.parametrize("binary", ["ccr_walk_test", "tgen_prepare_test"])
def test_short_task_seams(binary):
    path = REPO / "bin" / binary
    if not path.exists():
        pytest.skip(f"build {binary} first (make tests builds both)")
    r = subprocess.run([str(path)], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
