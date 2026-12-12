#!/usr/bin/env python3
"""tlt_fetch_build.py -- fetch STREAM + GAPBS, apply the ROI markers, build with the
frozen flags (plan 0.6), generate the GAPBS graphs natively, write build.json.

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 8.

Everything lands OUTSIDE the repo, under $TLT_ROOT/workloads (the root disk has
no room).  Every step is idempotent: an already-downloaded source, an
already-patched header and an already-generated graph are all re-used.

The flags are frozen by plan 0.6 and are load-bearing:
  -march=x86-64-v2   SSE4.2, no AVX -- matches the `-cpu Nehalem` the captures
                     use, so one TCG memory callback == one architectural access
  -fno-tree-loop-distribute-patterns
                     stops gcc turning the STREAM Copy loop into a memcpy call
  -fno-pie / -no-pie non-PIE, so .bss/.data addresses are static and two
                     captures of the same binary produce identical traces
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tlt_workloads import TLT_ROOT, CFLAGS, LDFLAGS, W  # noqa: E402

REPO = os.path.dirname(os.path.abspath(__file__)) + "/../../.."
# Repo-relative, because plan section 0.4 lists workload.patch_file among the
# manifest's required keys and a path that names the script inside THIS repo
# stays meaningful on another machine.  patch_sha256 beside it pins the
# contents; patch_file says which script those contents belong to.
PATCH_REL = "src/experiments/track_less_trace_sim/trace/patches"
PATCH = REPO + "/" + PATCH_REL
MARKER = REPO + "/src/experiments/track_less_trace_sim/trace/tlt_marker.h"
STREAM_URL = "https://www.cs.virginia.edu/stream/FTP/Code/stream.c"
GAPBS_URL = "https://github.com/sbeamer/gapbs"


def sha(p):
    """sha256 of a file, read in chunks (the .sg graphs are hundreds of MB)."""
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, **kw):
    print("+", " ".join(cmd), flush=True)
    return subprocess.run(cmd, check=True, **kw)


def cc_version(cc):
    return subprocess.run([cc, "--version"], capture_output=True, text=True).stdout.splitlines()[0]


def prior_build_json(path):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def build_stream(sizes=(131072, 16777216)):
    d = W + "/stream"
    os.makedirs(d, exist_ok=True)
    if not os.path.exists(d + "/stream.c"):
        run(["curl", "-L", "-o", d + "/stream.c", STREAM_URL])
    shutil.copy(MARKER, d)
    info = {"source_url": STREAM_URL, "source_sha256": sha(d + "/stream.c"), "cc": "gcc",
            "cc_version": cc_version("gcc"),
            "cflags": CFLAGS, "ldflags": LDFLAGS,
            "patch_file": PATCH_REL + "/stream_roi.py",
            "patch_sha256": sha(PATCH + "/stream_roi.py"),
            "marker_header_sha256": sha(MARKER), "binaries": {}}
    for variant in ("copy", "triad", "iter"):
        run(["python3", PATCH + "/stream_roi.py", d + "/stream.c", variant, f"{d}/stream_{variant}.c"])
        for n in sizes:
            out = f"{d}/stream_{variant}_{n}"
            cmd = ["gcc", *CFLAGS, f"-DSTREAM_ARRAY_SIZE={n}", "-DNTIMES=3", "-I" + d,
                   f"{d}/stream_{variant}.c", "-o", out, *LDFLAGS]
            run(cmd)
            info["binaries"][os.path.basename(out)] = {
                "cmd": cmd, "sha256": sha(out),
                "defines": {"STREAM_ARRAY_SIZE": n, "NTIMES": 3}}
    with open(d + "/build.json", "w") as f:
        json.dump(info, f, indent=2)
    print(f"stream: wrote {d}/build.json")


def build_gapbs(scales=(16, 20)):
    d = W + "/gapbs"
    os.makedirs(W, exist_ok=True)
    if not os.path.exists(d):
        run(["git", "clone", GAPBS_URL, d])
    commit = subprocess.run(["git", "-C", d, "rev-parse", "HEAD"],
                            capture_output=True, text=True).stdout.strip()
    # The commit is pinned at the first fetch and must match on every rebuild:
    # a different checkout is a different workload, not a rebuild of this one.
    pinned = prior_build_json(d + "/build.json").get("source_commit")
    if pinned and pinned != commit:
        sys.exit(f"gapbs: checkout is at {commit} but build.json pins {pinned}; "
                 f"`git -C {d} checkout {pinned}` or start a new workload tree")
    shutil.copy(MARKER, d + "/src/")
    run(["python3", PATCH + "/gapbs_roi.py", d + "/src/benchmark.h", d + "/src/benchmark.h"])
    cxxflags = ["-std=c++11", *CFLAGS]
    make_cmd = ["make", "-C", d, "SERIAL=1", "CXX=g++",
                "CXX_FLAGS=" + " ".join(cxxflags + LDFLAGS), "pr", "bfs", "converter"]
    made = run(make_cmd, capture_output=True, text=True)
    print(made.stdout, end="")
    info = {"source_url": GAPBS_URL, "source_commit": commit, "cc": "g++",
            "cc_version": cc_version("g++"), "cxxflags": cxxflags, "ldflags": LDFLAGS,
            "patch_file": PATCH_REL + "/gapbs_roi.py",
            "patch_sha256": sha(PATCH + "/gapbs_roi.py"), "marker_header_sha256": sha(MARKER),
            "make_cmd": make_cmd, "binaries": {}, "graphs": {}}
    for b in ("pr", "bfs", "converter"):
        # GAPBS has one pattern rule: `% : src/%.cc src/*.h ; $(CXX) $(CXX_FLAGS) $< -o $@`.
        # Reconstruct the full compile line from it, and cross-check it against the
        # line make actually echoed whenever this run rebuilt that target.
        cmd = ["g++", *cxxflags, *LDFLAGS, f"src/{b}.cc", "-o", b]
        echoed = [ln.strip() for ln in made.stdout.splitlines()
                  if ln.strip().startswith("g++ ") and ln.strip().endswith(f"-o {b}")]
        if echoed and echoed[0].split() != cmd:
            sys.exit(f"gapbs: make echoed {echoed[0]!r} but this script recorded {' '.join(cmd)!r}")
        info["binaries"][b] = {"cmd": cmd, "cwd": d, "sha256": sha(f"{d}/{b}"),
                               "rebuilt_this_run": bool(echoed)}
    for s in scales:
        sg = f"{d}/g{s}.sg"
        if not os.path.exists(sg):
            run([f"{d}/converter", "-g", str(s), "-b", sg])   # native, deterministic (GAPBS fixed seed)
        info["graphs"][f"g{s}.sg"] = {"cmd": [f"{d}/converter", "-g", str(s), "-b", sg],
                                      "sha256": sha(sg), "bytes": os.path.getsize(sg)}
    with open(d + "/build.json", "w") as f:
        json.dump(info, f, indent=2)
    print(f"gapbs: wrote {d}/build.json")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--only", choices=["stream", "gapbs"])
    a = ap.parse_args()
    print(f"TLT_ROOT={TLT_ROOT}  workloads={W}")
    if a.only in (None, "stream"):
        build_stream()
    if a.only in (None, "gapbs"):
        build_gapbs()
