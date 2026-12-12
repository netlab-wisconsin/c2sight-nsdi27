"""Execute the production AVX walk against guarded prefixes, without hardware."""
from pathlib import Path
import subprocess


def test_production_walk_guard_pages_and_accounting(tmp_path):
    repo = Path(__file__).resolve().parents[2]
    binary = tmp_path / "hwk_walk_test"
    subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-D_GNU_SOURCE",
                    "-I", str(repo), str(repo / "tests/unit/hwk_walk_test.c"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
