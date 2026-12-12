"""tlt_capture.py -- one deterministic capture of one pre-registered workload.

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 9.
Design spec:     doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md sections 3.1, 5.3.

Runs qemu-x86_64 with libtlt_memtrace.so under the frozen environment of plan
section 0.6, then `tlt_trace_tool verify` and `stat`, then writes
trace_manifest.json with the six gates.

A captured trace is FROZEN.  Its trace_sha256 identifies it, and every input
that could change those bytes -- the binary, its inputs, the ROI selection, the
compiler flags, the -cpu model, the environment block, the working directory --
is recorded in the manifest.  Change one and the result is a new trace_id, so
this script refuses to write into a directory that already holds a manifest.

Exit codes:
  0  every hard gate passed.  G-T4 (coverage) may be false: a workload smaller
     than the modelled cache is a legitimate input, not a failure.
  1  a hard gate failed (G-T1 completeness, G-T2 supportedness, G-T5 access
     size, G-T6 ROI closure).  The trace directory is KEPT so it can be read.
  2  the capture itself failed -- QEMU exited non-zero, or a tool is missing.
"""
import argparse
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tlt_workloads import (ENV, MAX_CACHE_BYTES, QEMU_CPU,  # noqa: E402
                           TLT_ROOT, WORKLOADS, ZSTD_LEVEL)
import tlt_manifest as M                                        # noqa: E402

REPO = os.path.abspath(os.path.dirname(os.path.abspath(__file__)) + "/../../..")
SO = REPO + "/bin/libtlt_memtrace.so"
TOOL = REPO + "/bin/tlt_trace_tool"
UTC = "%Y-%m-%dT%H:%M:%SZ"


def _now():
    return time.strftime(UTC, time.gmtime())


def toolchain():
    """The frozen capture toolchain, recorded by tlt_toolchain.py."""
    path = TLT_ROOT + "/toolchain/toolchain.json"
    if not os.path.exists(path):
        raise SystemExit("%s missing -- run tlt_toolchain.py (plan Task 1)" % path)
    tc = json.load(open(path))
    if not tc.get("qemu_plugin_support"):
        raise SystemExit("%s says this qemu-x86_64 has no plugin support" % path)
    return tc["qemu_binary"], tc


def preflight():
    """Refuse early and by name.  A missing plugin would otherwise show up as
    an empty trace directory and a confusing gate failure."""
    missing = [p for p in (SO, TOOL) if not os.path.exists(p)]
    if missing:
        raise SystemExit("missing: %s -- run `make tlt_plugin tlt_trace_tool`"
                         % ", ".join(missing))


def plugin_args(out_dir, roi, zstd):
    sel = ("roi_skip=%d,roi_count=%d" % (roi["skip"], roi["count"])
           if roi["mode"] == "marker" else
           "roi_start=%d,roi_end=%d" % (roi["start"], roi["end"]))
    return "%s,out=%s,zstd=%d,roi=%s,%s" % (SO, out_dir, zstd, roi["mode"], sel)


def capture_once(wl_id, out_dir, zstd):
    wl = WORKLOADS[wl_id]
    binary = (wl["binary"] if os.path.isabs(wl["binary"])
              else REPO + "/" + wl["binary"])
    if not os.path.exists(binary):
        raise SystemExit("%s: binary %s not built (plan Task 5 / Task 8)"
                         % (wl_id, binary))
    for p in wl["inputs"]:
        if not os.path.exists(p):
            raise SystemExit("%s: input %s missing (tlt_fetch_build.py)" % (wl_id, p))
    qemu, tc = toolchain()
    pargs = plugin_args(out_dir, wl["roi"], zstd)
    cmd = [qemu, "-cpu", QEMU_CPU, "-plugin", pargs, binary, *wl["argv"]]
    os.makedirs(out_dir, exist_ok=True)
    started = _now()
    t0 = time.time()
    with open(out_dir + "/capture.log", "w") as log:
        log.write("+ " + " ".join(cmd) + "\n")
        log.write("env=" + json.dumps(ENV, sort_keys=True) + "\n")
        log.write("cwd=" + out_dir + "\nstart_utc=" + started + "\n\n")
        log.flush()
        rc = subprocess.run(cmd, env=dict(ENV), cwd=out_dir, stdout=log,
                            stderr=subprocess.STDOUT).returncode
    return dict(cmd=cmd, plugin_args=pargs, binary=binary, cwd=out_dir, exit_code=rc,
                wall_s=round(time.time() - t0, 3), qemu=qemu, toolchain=tc,
                capture_start_utc=started, capture_end_utc=_now())


def finish(wl_id, trace_id, out_dir, run, twice_dir=None):
    wl = WORKLOADS[wl_id]
    verify = subprocess.run([TOOL, "verify", out_dir], capture_output=True,
                            text=True)
    with open(out_dir + "/capture.log", "a") as log:
        log.write("\n== tlt_trace_tool verify (rc=%d) ==\n%s%s"
                  % (verify.returncode, verify.stdout, verify.stderr))
    stat = subprocess.run([TOOL, "stat", out_dir], capture_output=True, text=True)
    if stat.returncode != 0:
        with open(out_dir + "/capture.log", "a") as log:
            log.write("\n== tlt_trace_tool stat FAILED (rc=%d) ==\n%s%s"
                      % (stat.returncode, stat.stdout, stat.stderr))
        print("%s: `tlt_trace_tool stat` failed, see capture.log" % trace_id)
        return 2
    stats = json.loads(stat.stdout)
    json.dump(stats, open(out_dir + "/stats.json", "w"), indent=2)
    kv = M.read_kv(out_dir + "/plugin_counts.kv")

    det = None
    if twice_dir:
        a = M.sha256_file(out_dir + "/trace.tlt.zst")
        b = M.sha256_file(twice_dir + "/trace.tlt.zst")
        # G-T3 as frozen compares the whole file, which folds in WHERE the ROI
        # landed in the instruction stream.  A workload that does wall-clock
        # dependent work before its ROI moves that position every run -- STREAM
        # spins in checktick() until the clock ticks -- so the file hash can
        # differ while every recorded access is identical.  content_fnv1a64 is
        # the same digest with the absolute-seq fields blanked, and it is the
        # one that has to be stable for two captures to replay the same.
        cb = json.loads(subprocess.run([TOOL, "stat", twice_dir], check=True,
                                       capture_output=True, text=True).stdout
                        ).get("content_fnv1a64")
        ca = stats.get("content_fnv1a64")
        det = {"checked": True, "first_sha256": a, "second_sha256": b,
               "identical": a == b,
               "first_content_fnv1a64": ca, "second_content_fnv1a64": cb,
               "content_identical": ca is not None and ca == cb}
        json.dump(det, open(twice_dir + "/result.json", "w"), indent=2)

    build = {}
    bj = os.path.dirname(run["binary"]) + "/build.json"
    if os.path.exists(bj):
        build = json.load(open(bj))
    extra = dict(
        binary_path=run["binary"],
        plugin_so_sha256=M.sha256_file(SO),
        qemu_plugin_header_sha256=run["toolchain"]["qemu_plugin_header_sha256"],
        source_hashes={k: v for k, v in build.items()
                       if k.startswith("source_") or k == "patch_sha256"},
        workload={"name": wl_id, "build": wl["build"],
                  "binary_path": run["binary"], "argv": wl["argv"],
                  # The cwd QEMU actually ran in, not the binary's directory:
                  # the environment block and argv sit on the guest stack, so a
                  # different cwd string moves every stack address and changes
                  # the trace.  A manifest that names the wrong one describes a
                  # capture environment that was never used.
                  "env": ENV, "cwd": run["cwd"],
                  "defines": wl.get("defines"), "variant": wl.get("variant"),
                  **{k: build.get(k) for k in
                     ("source_url", "source_commit", "cc", "cc_version",
                      "cflags", "cxxflags", "ldflags", "patch_file",
                      "patch_sha256")}},
        qemu={"binary": run["qemu"],
              "version_string": run["toolchain"]["qemu_version_string"],
              "cpu_model": QEMU_CPU, "argv": run["cmd"],
              "plugin_args": run["plugin_args"],
              "QEMU_PLUGIN_VERSION": run["toolchain"]["QEMU_PLUGIN_VERSION"]},
        exit_code=run["exit_code"], wall_s=run["wall_s"], determinism=det,
        repo={"git_sha": subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                                        capture_output=True, text=True).stdout.strip(),
              "dirty": bool(subprocess.run(["git", "-C", REPO, "status", "--porcelain"],
                                           capture_output=True, text=True).stdout.strip())},
        # Plan section 0.4 asks for both ends of the capture window.
        timestamps={"capture_start_utc": run["capture_start_utc"],
                    "capture_end_utc": run["capture_end_utc"]})
    m = M.build_manifest(out_dir, trace_id, wl_id, wl, kv, stats,
                         verify.returncode, extra, verify.stdout)
    json.dump(m, open(out_dir + "/trace_manifest.json", "w"), indent=2)

    g = m["gates"]
    # The plan's Task 9 contract names the exit-1 gates exactly: "1 = 任一
    # G-T1/2/5/6 失败".  G-T3 is deliberately not among them -- section 0.8
    # marks it optional, and --twice is opt-in -- so a determinism mismatch is
    # reported loudly and left to a human rather than failing the run.
    hard = [k for k in ("G-T1", "G-T2", "G-T5", "G-T6") if g[k]["pass"] is False]
    verdict = " ".join(
        "%s:%s" % (k, "ok" if v["pass"] else ("-" if v["pass"] is None else "FAIL"))
        for k, v in g.items())
    print("%s: records_mem=%s footprint=%s unsupported=%s gates= %s"
          % (trace_id, m["records"]["mem"], stats.get("footprint_bytes"),
             m["census"]["unsupported_in_roi"], verdict))
    for k in hard:
        print("    %s FAILED: %s" % (k, g[k]["why"]))
    if g["G-T3"]["pass"] is False:
        same = det and det.get("content_identical")
        print("    G-T3 FAILED (not an exit-1 gate, per plan Task 9): "
              "two captures produced different trace_sha256.")
        print("    content_fnv1a64 %s -- %s"
              % ("MATCHES" if same else "ALSO DIFFERS",
                 "every recorded access is identical; only the ROI's absolute "
                 "instruction position moved (pre-ROI wall-clock work)"
                 if same else
                 "the access stream itself is not reproducible"))
    return 1 if hard else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--workload", help="one workload_id from tlt_workloads.WORKLOADS")
    ap.add_argument("--pilot", action="store_true",
                    help="capture every registered workload, small ones first")
    ap.add_argument("--list", action="store_true", help="print the registry and exit")
    ap.add_argument("--tag", default="", help="suffix for the trace_id")
    ap.add_argument("--twice", action="store_true",
                    help="capture a second time and compare sha256 (gate G-T3); "
                         "this doubles the trace directory's size")
    ap.add_argument("--zstd", type=int, default=ZSTD_LEVEL)
    a = ap.parse_args()

    if a.list:
        for wid, wl in WORKLOADS.items():
            print("%-20s %-8s %s" % (wid, wl["build"], wl["roi"]))
        return 0
    if not (a.workload or a.pilot):
        ap.error("need --workload <id>, --pilot or --list")
    if a.workload and a.workload not in WORKLOADS:
        ap.error("unknown workload %r; --list shows the registry" % a.workload)

    preflight()
    # Small first, so a broken chain is found on a workload that captures in
    # seconds rather than after a multi-hundred-MB trace (ds section 4.3: a
    # short pilot freezes the inputs before the long captures).  The key is the
    # pre-registered coverage expectation, which is exactly the small/large
    # split; `sorted` is stable, so registry order survives inside each group.
    def _big(w):
        """Is this a large capture?  The pre-registered coverage expectation
        answers it when the row has one; gapbs_bfs_g20 does not (its expect
        block only pre-registers unsupported), so fall back to the size of the
        inputs it loads -- which is what actually makes the capture long."""
        wl = WORKLOADS[w]
        if "covers_max_cache" in wl["expect"]:
            return bool(wl["expect"]["covers_max_cache"])
        return sum(os.path.getsize(p) for p in wl["inputs"]
                   if os.path.exists(p)) > MAX_CACHE_BYTES

    ids = sorted(WORKLOADS, key=_big) if a.pilot else [a.workload]
    worst = 0
    for wl_id in ids:
        trace_id = wl_id + "__" + time.strftime("%Y%m%d") + (("__" + a.tag) if a.tag else "")
        out = "%s/traces/%s" % (TLT_ROOT, trace_id)
        if os.path.exists(out + "/trace_manifest.json"):
            print("%s: already captured -- a frozen trace is never overwritten "
                  "(use --tag)" % out)
            worst = max(worst, 2)
            continue
        if os.path.isdir(out):
            # No manifest, so nothing was frozen here: a previous attempt died
            # before finishing.  Overwriting is right, but say so -- silently
            # reusing a directory is how a stale pcs.csv survives a re-capture.
            print("%s: incomplete directory from an earlier attempt, recapturing" % out)
        run = capture_once(wl_id, out, a.zstd)
        if run["exit_code"] != 0:
            print("%s: qemu exit %d, see %s/capture.log"
                  % (trace_id, run["exit_code"], out))
            worst = max(worst, 2)
            continue
        twice = None
        if a.twice:
            twice = out + "/determinism"
            second = capture_once(wl_id, twice, a.zstd)
            if second["exit_code"] != 0:
                print("%s: second capture exited %d; G-T3 not checked"
                      % (trace_id, second["exit_code"]))
                twice = None
        worst = max(worst, finish(wl_id, trace_id, out, run, twice))
    return worst


if __name__ == "__main__":
    sys.exit(main())
