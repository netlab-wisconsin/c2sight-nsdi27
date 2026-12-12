"""tests/unit/test_tlt_e2e.py -- the whole trace chain on a hand-computable
workload.  Skips (does not fail) when QEMU or the plugin is absent, so `make
check` stays green on a laptop; on the rig after plan Task 5 it MUST run.

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 5 Step 1
(+ Task 6 Step 4, which turns the TOOL.exists() branch into a hard gate).
The expected counts are frozen in that sheet's section 0.9, rows
synth_scan2_1k and synth_hotcold_4k."""
import glob, json, os, pathlib, shutil, subprocess, tempfile
import pytest

ROOT = pathlib.Path(__file__).resolve().parents[2]
TLT_ROOT = os.environ.get(
    "TLT_ROOT", os.path.abspath(os.path.join(os.path.dirname(__file__), "../../log/track_less_trace_sim")))


def _has_plugin_support(qemu):
    """The same probe tlt_toolchain.py uses: a plugin-enabled build accepts the
    OPTION and then fails to dlopen the FILE `help.so`; a build without plugin
    support rejects the option itself with `unknown option 'plugin'`."""
    try:
        r = subprocess.run([qemu, "-plugin", "help", "/bin/true"],
                           capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return False
    out = r.stdout + r.stderr
    return "cannot open shared object file" in out or "help.so" in out


def _qemu():
    """The SAME qemu-x86_64 the captures use, which is rarely the one on PATH.

    Ubuntu's `qemu-user` package is built without TCG plugin support -- it
    rejects `-plugin` outright -- so the rig runs a source build recorded in
    toolchain.json (plan section 11.15).  Resolving through PATH would silently
    test a different binary from the one every trace was captured with, and on
    this box it would test one that cannot load the plugin at all: the test
    would FAIL rather than skip, for a reason that has nothing to do with the
    code under test.

    So every candidate is PROBED, not trusted, and one that cannot load a
    plugin counts as absent.  Returns (path, "") on success and
    (None, reason) otherwise; the reason names what was tried and why it was
    rejected, and becomes the skip message."""
    tried = []
    cands = []
    try:
        tc = json.load(open(TLT_ROOT + "/toolchain/toolchain.json"))
        cands.append((tc["qemu_binary"], "toolchain.json"))
    except (OSError, ValueError, KeyError):
        tried.append("no usable %s/toolchain/toolchain.json" % TLT_ROOT)
    for p in sorted(glob.glob(TLT_ROOT + "/toolchain/qemu-*-install/bin/qemu-x86_64")):
        cands.append((p, "source build"))
    w = shutil.which("qemu-x86_64")
    if w:
        cands.append((w, "PATH"))
    else:
        tried.append("no qemu-x86_64 on PATH")

    seen = set()
    for path, origin in cands:
        if path in seen:
            continue
        seen.add(path)
        if not os.path.exists(path):
            tried.append("%s (%s) does not exist" % (path, origin))
        elif not _has_plugin_support(path):
            tried.append("%s (%s) has NO TCG plugin support -- it rejects "
                         "-plugin, so it cannot run libtlt_memtrace.so" % (path, origin))
        else:
            return path, ""
    return None, ("no plugin-enabled qemu-x86_64: " + "; ".join(tried) +
                  ". Build 8.2.2 with --enable-plugins and record it with "
                  "tlt_toolchain.py (plan Task 1 Step 3, section 11.15).")


QEMU, QEMU_WHY = _qemu()
SO, SYNTH, TOOL = ROOT / "bin/libtlt_memtrace.so", ROOT / "bin/tlt_synth", ROOT / "bin/tlt_trace_tool"

# One reason string, built once, so a skip says WHICH of the three pieces is
# missing instead of the old catch-all "qemu or plugin/synth not built".
SKIP = "; ".join(r for r in (
    QEMU_WHY,
    "" if SO.exists() else "%s not built (make tlt_plugin)" % SO,
    "" if SYNTH.exists() else "%s not built (make tlt_synth)" % SYNTH) if r)


def kv(path):
    out = {}
    for line in path.read_text().splitlines():
        k, v = line.split("=", 1)
        out[k] = int(v, 0) if v.lstrip("-").isdigit() or v.startswith("0x") else v
    return out


@pytest.mark.skipif(bool(SKIP), reason=SKIP)
def test_scan2_1k():
    with tempfile.TemporaryDirectory() as d:
        env = {"PATH": "/usr/bin:/bin", "HOME": "/nonexistent", "LANG": "C", "LC_ALL": "C"}
        subprocess.run([QEMU, "-cpu", "Nehalem", "-plugin", f"{SO},out={d},roi=marker,roi_skip=0,roi_count=2",
                        str(SYNTH), "--pattern", "scan2", "--lines", "1024"], check=True, env=env, cwd=d)
        c = kv(pathlib.Path(d) / "plugin_counts.kv")
        assert c["records_mem"] == 2048 and c["op_r"] == 2048 and c["op_w"] == 0
        assert c["size_8"] == 2048 and c["records_roi_begin"] == 2 and c["records_roi_end"] == 2
        assert c["roi_complete"] == 1 and c["vcpus_multi_seen"] == 0 and c["roi_pairs_seen_total"] == 2
        assert c["class_lock"] == 0 and c["class_rep_string"] == 0
        assert not [k for k in c if k.startswith("syscall_")]
        if TOOL.exists():
            subprocess.run([TOOL, "verify", d], check=True)
            st = subprocess.run([TOOL, "stat", d], check=True, capture_output=True, text=True).stdout
            import json; s = json.loads(st)
            assert s["unique_lines_64b"] == 1024 and s["cross_line_accesses"] == 0
            assert s["reuse_hist"][40] == 1024 and s["reuse_hist"][10] == 1024   # 1024 cold + 1024 at distance 1023 -> bucket 10 = [2^9, 2^10)


@pytest.mark.skipif(bool(SKIP), reason=SKIP)
def test_hotcold_4k():
    with tempfile.TemporaryDirectory() as d:
        env = {"PATH": "/usr/bin:/bin", "HOME": "/nonexistent", "LANG": "C", "LC_ALL": "C"}
        subprocess.run([QEMU, "-cpu", "Nehalem", "-plugin", f"{SO},out={d},roi=marker,roi_skip=0,roi_count=1",
                        str(SYNTH), "--pattern", "hotcold", "--lines", "4096"], check=True, env=env, cwd=d)
        c = kv(pathlib.Path(d) / "plugin_counts.kv")
        assert c["records_mem"] == 8192 and c["op_r"] == 4096 and c["op_w"] == 4096
        assert c["size_8"] == 4096 and c["size_1"] == 4096
        if TOOL.exists():
            import json
            s = json.loads(subprocess.run([TOOL, "stat", d], check=True, capture_output=True, text=True).stdout)
            assert s["unique_lines_64b"] == 4097 and s["reuse_hist"][1] == 4095 and s["reuse_hist"][40] == 4097   # hot line: distance 1 (one cold line between)
            # The 1-byte store lands at offset 7 of the cold line, so its
            # byte_mask is 1<<7.  dump prints the mask zero-padded to 16 hex
            # digits, so a substring hunt for "0x80" never matches -- parse the
            # CSV and check the store row's mask, line and size outright.
            import csv, io
            dump = subprocess.run([TOOL, "dump", d, "--split", "--limit", "4"],
                                  check=True, capture_output=True, text=True).stdout
            rows = list(csv.DictReader(io.StringIO(dump)))
            stores = [r for r in rows if r["op"] == "W"]
            assert stores, dump
            w = stores[0]
            assert int(w["byte_mask"], 16) == 1 << 7, dump
            assert w["size_bytes"] == "1" and w["sub_seq"] == "0", dump
            assert int(w["address"], 16) - int(w["line_address"], 16) == 7, dump
