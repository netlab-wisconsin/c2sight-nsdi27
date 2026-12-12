#!/usr/bin/env python3
"""Validate relative documentation links, the manual tree and experiment index.
Historical run references under log/ and examples in fenced code are excluded.
"""
from __future__ import annotations

import argparse
import pathlib
import re
import sys
import urllib.parse

# [text](target) -- target captured up to the first ')'
LINK = re.compile(r"\[[^\]]*\]\(([^)]+)\)")
FENCE = re.compile(r"^\s*(```|~~~)")
SKIP_PREFIX = ("http://", "https://", "mailto:", "#", "ftp://", "//")
INDEX_FILES = ("README.md", "CLAUDE.md", "MEMORY.md", "THIRD_PARTY_NOTICES.md")
# Untracked run-output trees: provenance pointers, not navigable links.
SKIP_TREES = ("log/",)


def markdown_files(root: pathlib.Path) -> list[pathlib.Path]:
    files = [
        f
        for f in sorted(root.glob("doc/**/*.md"))
        if "doc/discard/" not in f.as_posix()
        and "/_backup/" not in f.as_posix()
    ]
    # The per-experiment / per-test READMEs. Scanned since 2026-08-09: before
    # that, a README whose directory moved kept its old relative prefixes and
    # nothing caught it.
    for tree in ("src", "tests", "python", "artifact"):
        files += sorted(root.glob(f"{tree}/**/*.md"))
    files += [root / n for n in INDEX_FILES if (root / n).exists()]
    # The damaged directories quarantined in .gitignore are not source trees.
    return [f for f in files if not any(re.search(r"\.CORRUPT-\d+$", d) for d in f.parts)
            and ".pytest_cache" not in f.parts]


def clean_target(raw: str) -> str:
    """Strip the optional link title and any #anchor.

    NOT a plain split on space: this repo has paths containing spaces
    (doc/closed_issues/CDC _fix_plan.md, several manual PDFs), so only the
    ' "title"' form is stripped.
    """
    t = raw.strip()
    if ' "' in t:
        t = t.split(' "', 1)[0]
    if " '" in t:
        t = t.split(" '", 1)[0]
    return t.split("#", 1)[0].strip()


def scan(root: pathlib.Path) -> list[str]:
    bad: list[str] = []
    links = {}
    for f in markdown_files(root):
        links[f] = set()
        try:
            text = f.read_text(errors="replace")
        except OSError as e:  # pragma: no cover
            bad.append(f"{f}: unreadable ({e})")
            continue
        in_fence = False
        for lineno, line in enumerate(text.splitlines(), 1):
            if FENCE.match(line):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            for raw in LINK.findall(line):
                if raw.strip().startswith(SKIP_PREFIX):
                    continue
                target = clean_target(raw)
                if not target:
                    continue
                dest = (f.parent / urllib.parse.unquote(target)).resolve()
                links[f].add(dest)
                if f.is_relative_to(root / "artifact") and "#" in raw and dest.suffix == ".md" and dest.is_file():
                    anchor = raw.split("#", 1)[1]
                    headings = {re.sub(r"[^\w -]", "", h.lower()).replace(" ", "-")
                                for h in re.findall(r"^#+ (.+)$", dest.read_text(), re.M)}
                    if anchor and anchor not in headings:
                        bad.append(f"{f}:{lineno} -> {raw}")
                # normalise ../log/x and log/x alike before the tree check
                norm = target.lstrip("./")
                while norm.startswith("../"):
                    norm = norm[3:]
                if norm.startswith(SKIP_TREES):
                    continue
                # A markdown link may PERCENT-ENCODE its target, which is the
                # only way to write a path containing a space without the
                # ' "title"' form biting: [Intel IP User Guide](
                # ../../manuals/CXL%20IP%20user%20guide.pdf).  Every renderer
                # decodes it; this checker did not, and reported the one real
                # file it points at as broken.  Try the literal path first so
                # a filename that genuinely contains a percent sign still
                # resolves.
                if not ((f.parent / target).exists()
                        or (f.parent / urllib.parse.unquote(target)).exists()):
                    rel = f.relative_to(root) if root in f.parents or f.parent == root else f
                    bad.append(f"{rel}:{lineno} -> {target}")
    manual = root / "artifact/docs"
    if manual.is_dir():
        reached = set()
        stack = [root / "README.md"]
        while stack:
            page = stack.pop()
            if page not in reached:
                reached.add(page)
                stack.extend(links.get(page, ()))
        for page in links:
            if page.is_relative_to(root / "artifact") and page not in reached:
                bad.append(f"Manual page unreachable from README: {page}")
        destinations = {dest for page, targets in links.items()
                        if page.parent == manual / "experiments" for dest in targets}
        for tree in ("src", "python"):
            for exp in (root / tree / "experiments").glob("*"):
                if not exp.is_dir() or ".CORRUPT-" in exp.name:
                    continue
                if not any(p.suffix in {".py", ".c", ".md", ".sh", ".mk"} for p in exp.iterdir()):
                    continue
                if not any(d.is_relative_to(exp) for d in destinations):
                    bad.append(f"Missing experiment entry: {exp}")
    return bad


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", default=".", help="repository root (default: .)")
    args = ap.parse_args()
    root = pathlib.Path(args.root).resolve()
    bad = scan(root)
    for b in bad:
        print(f"BROKEN LINK  {b}")
    print(f"[check_doc_links] {len(bad)} broken link(s)")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
