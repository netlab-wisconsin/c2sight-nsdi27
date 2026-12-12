"""Unit tests for scripts/check_doc_links.py (no root, no hardware)."""
from __future__ import annotations

import pathlib
import subprocess
import sys

SCRIPT = pathlib.Path(__file__).resolve().parents[2] / "scripts" / "check_doc_links.py"


def run(root: pathlib.Path) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(root)],
        capture_output=True,
        text=True,
    )


def make_doc(root: pathlib.Path, name: str, body: str) -> pathlib.Path:
    p = root / "doc" / name
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(body)
    return p


def test_reports_broken_relative_link(tmp_path):
    make_doc(tmp_path, "a.md", "see [b](b.md)\n")
    r = run(tmp_path)
    assert r.returncode == 1
    assert "b.md" in r.stdout


def test_accepts_resolvable_link(tmp_path):
    make_doc(tmp_path, "a.md", "see [b](b.md)\n")
    make_doc(tmp_path, "b.md", "hi\n")
    assert run(tmp_path).returncode == 0


def test_ignores_http_mailto_and_anchors(tmp_path):
    make_doc(
        tmp_path,
        "a.md",
        "[x](https://example.com) [y](#section) [z](mailto:a@b.c) [w](http://a.b)\n",
    )
    assert run(tmp_path).returncode == 0


def test_link_with_anchor_checks_file_part_only(tmp_path):
    make_doc(tmp_path, "a.md", "[b](b.md#sec)\n")
    make_doc(tmp_path, "b.md", "hi\n")
    assert run(tmp_path).returncode == 0


def test_filename_with_space_is_not_truncated(tmp_path):
    """Regression: a plain split on ' ' broke doc/closed_issues/CDC _fix_plan.md."""
    make_doc(tmp_path, "a.md", "[c](CDC _fix_plan.md)\n")
    make_doc(tmp_path, "CDC _fix_plan.md", "hi\n")
    assert run(tmp_path).returncode == 0


def test_link_title_is_stripped(tmp_path):
    make_doc(tmp_path, "a.md", '[b](b.md "the title")\n')
    make_doc(tmp_path, "b.md", "hi\n")
    assert run(tmp_path).returncode == 0


def test_discard_directory_is_skipped(tmp_path):
    make_doc(tmp_path, "discard/old.md", "[gone](nowhere.md)\n")
    assert run(tmp_path).returncode == 0


def test_subdirectory_links_resolve_relative_to_their_own_file(tmp_path):
    make_doc(tmp_path, "sub/a.md", "[up](../top.md)\n")
    make_doc(tmp_path, "top.md", "hi\n")
    assert run(tmp_path).returncode == 0


def test_links_inside_fenced_code_blocks_are_ignored(tmp_path):
    """Specs embed template READMEs and test fixtures whose links are examples."""
    make_doc(
        tmp_path,
        "a.md",
        "real text\n"
        "```markdown\n"
        "see [b](does_not_exist.md)\n"
        "```\n"
        "more text\n",
    )
    assert run(tmp_path).returncode == 0


def test_tilde_fence_also_ignored(tmp_path):
    make_doc(tmp_path, "a.md", "~~~\n[b](nope.md)\n~~~\n")
    assert run(tmp_path).returncode == 0


def test_link_after_a_closed_fence_is_still_checked(tmp_path):
    make_doc(tmp_path, "a.md", "```\n[x](inside.md)\n```\n[y](outside.md)\n")
    r = run(tmp_path)
    assert r.returncode == 1
    assert "outside.md" in r.stdout
    assert "inside.md" not in r.stdout


def test_log_provenance_pointers_are_skipped(tmp_path):
    """log/ is untracked scratch the user prunes by hand; a run-dir pointer must
    not fail `make check` in a fresh clone or a git worktree."""
    make_doc(tmp_path, "findings.md", "measured in [that run](../log/foo_20260724/)\n")
    make_doc(tmp_path, "sub/x.md", "see [run](log/bar/) and [r2](./log/baz/)\n")
    assert run(tmp_path).returncode == 0


def test_path_merely_starting_with_log_is_still_checked(tmp_path):
    make_doc(tmp_path, "a.md", "[x](logbook.md)\n")
    r = run(tmp_path)
    assert r.returncode == 1
    assert "logbook.md" in r.stdout


def test_index_files_at_repo_root_are_checked(tmp_path):
    (tmp_path / "doc").mkdir(parents=True, exist_ok=True)
    (tmp_path / "MEMORY.md").write_text("[x](doc/nope.md)\n")
    r = run(tmp_path)
    assert r.returncode == 1
    assert "doc/nope.md" in r.stdout


def test_manual_requires_reachable_pages_and_experiment_coverage(tmp_path):
    manual = tmp_path / "artifact/docs/experiments"
    manual.mkdir(parents=True)
    exp = tmp_path / "python/experiments/alpha"
    exp.mkdir(parents=True)
    (exp / "main.py").touch()
    (manual / "README.md").write_text("# Experiments\n")
    result = run(tmp_path)
    assert "unreachable" in result.stdout
    assert "Missing experiment entry" in result.stdout
    (tmp_path / "README.md").write_text("[index](artifact/docs/experiments/README.md)\n")
    (manual / "README.md").write_text("[driver](../../../python/experiments/alpha/main.py)\n")
    assert run(tmp_path).returncode == 0


def test_manual_anchor_and_quarantined_tree(tmp_path):
    manual = tmp_path / "artifact/docs"
    manual.mkdir(parents=True)
    (tmp_path / "README.md").write_text("[start](artifact/docs/start.md)\n")
    (manual / "start.md").write_text("# Quick start\n[go](start.md#missing)\n")
    assert run(tmp_path).returncode == 1
    (manual / "start.md").write_text("# Quick start\n[go](start.md#quick-start)\n")
    make_doc(tmp_path, "a.CORRUPT-20260831/test.md", "[old](missing.md)\n")
    assert run(tmp_path).returncode == 0
