"""tlt_manifest.py -- plugin_counts.kv -> trace_manifest.json, plus the six
trace gates (plan sections 0.4 and 0.8).

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 7 Step 3.

The plugin writes raw counters to plugin_counts.kv at exit; tlt_trace_tool
writes stats.json.  This module is the only place those two, the frozen
workload row and the capture-time facts are merged, so trace_manifest.json is
the single authority for what a trace is.

The six gates (plan section 0.8):

  G-T1 integrity     tlt_trace_tool verify passed (rc == 0)
  G-T2 supported     unsupported_in_roi == 0
  G-T3 determinism   two captures hash the same; None when not checked
  G-T4 coverage      footprint_bytes >= 2 * MAX_CACHE_BYTES -- INFORMATIONAL,
                     a small variant is meant not to cover the cache
  G-T5 size          no access wider than 16 B (the -cpu / -march freeze held)
  G-T6 roi           the ROI the capture asked for actually happened

gates() does NOT look at `expect`.  Expected-vs-measured is a human
comparison (Task 9 Step 2); the manifest carries `expect` through verbatim and
a mismatch is written up, never edited away.
"""
import hashlib
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # loaded by path
from tlt_workloads import SYS_OK, SYS_ADDR_SPACE, MAX_CACHE_BYTES  # noqa: E402

# unsupported_in_roi = these counters + every syscall outside the two
# whitelists (plan section 0.4).  A fence has no defined semantics in V1, so it
# counts as unsupported even though it is not an access.
UNSUPPORTED_KEYS = ("class_lock", "class_xchg_mem", "class_nt_store",
                    "class_rep_string", "records_fence", "mmap_file_in_roi")


def read_kv(path):
    """Read the plugin's key=value counter file.  Values that parse as an
    integer become ints (0x... included); the rest stay strings (roi_mode)."""
    out = {}
    with open(path) as f:
        for line in f:
            line = line.rstrip("\n")
            if not line or "=" not in line:
                continue
            k, v = line.split("=", 1)
            try:
                out[k] = int(v, 0)
            except ValueError:
                out[k] = v
    return out


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def census_missing(kv):
    """The counters G-T2 needs that this plugin_counts.kv does not carry.

    Every one of them is written unconditionally by the plugin, so an absent
    key means the file is not one of ours or is truncated -- and `kv.get(k, 0)`
    would then read "no atomics, no fences, no NT stores" off a file that never
    counted them.  That is a gate reporting pass on no evidence, which is worse
    than a gate reporting fail."""
    return [k for k in UNSUPPORTED_KEYS if k not in kv]


def unsupported(kv):
    """(unsupported_in_roi, breakdown) from the plugin counters."""
    why = {}
    for k in UNSUPPORTED_KEYS:
        if kv.get(k, 0):
            why[k] = kv[k]
    for k, v in kv.items():
        if k.startswith("syscall_") and v:
            nr = int(k[len("syscall_"):])
            if nr not in SYS_OK and nr not in SYS_ADDR_SPACE:
                why[k] = v
    return sum(why.values()), why


def _gate(ok, why):
    return {"pass": ok, "why": why}


def _verify_blame(verify_out):
    """(gate the C verifier blamed, a printable reason) from its stdout."""
    if not verify_out:
        return "G-T1", ""
    gate, why = "G-T1", ""
    for line in verify_out.splitlines():
        if line.startswith("failed_gate=") and line[len("failed_gate="):].strip():
            gate = line[len("failed_gate="):].strip()
        elif line.startswith("why="):
            why = line[len("why="):].strip()
    # `why` already opens with "G-T5:" / "G-T6:" at those two sites, so the
    # gate name is not repeated here.
    return gate, ((" " + why) if why else "")


def gates(kv, stats, verify_rc, expect, determinism=None, verify_out=None):
    """The six trace gates.  `expect` is accepted and deliberately unused --
    the pre-registered expectation is compared by a human, not by a gate.

    `verify_out` is `tlt_trace_tool verify` stdout.  The tool checks three of
    the six gates and returns one exit code for all of them, so without its
    `failed_gate=` line a trace rejected for a 32 B access (G-T5) or an
    unfinished ROI (G-T6) is recorded as an integrity failure (G-T1) and the
    reader goes looking for a corrupt file that does not exist."""
    del expect
    g = {}
    blamed, detail = _verify_blame(verify_out)
    if verify_rc == 0:
        g["G-T1"] = _gate(True, "tlt_trace_tool verify rc=0")
    elif blamed == "G-T1":
        g["G-T1"] = _gate(False, "tlt_trace_tool verify rc=1:%s" % detail)
    else:
        g["G-T1"] = _gate(True, "integrity is intact; verify rc=1 is %s" % blamed)

    missing = census_missing(kv)
    n, why = unsupported(kv)
    if missing:
        g["G-T2"] = _gate(False, "plugin_counts.kv is missing the census counters "
                                 "%s -- G-T2 has no evidence to judge" % ",".join(missing))
    else:
        g["G-T2"] = _gate(n == 0,
                          "unsupported_in_roi=%d %s" % (n, json.dumps(why)))

    g["G-T3"] = _gate(
        None if determinism is None else determinism["identical"],
        "not checked" if determinism is None
        else "second sha256 %s" % determinism["second_sha256"])

    fp = stats.get("footprint_bytes", 0)
    g["G-T4"] = _gate(
        fp >= 2 * MAX_CACHE_BYTES,
        "footprint_bytes=%d vs 2*max_cache=%d (informational)"
        % (fp, 2 * MAX_CACHE_BYTES))

    big = sum(int(stats.get("size_hist", {}).get(s, 0))
              for s in ("32", "64", "128"))
    g["G-T5"] = _gate(big == 0 and blamed != "G-T5", "accesses >16 B: %d%s"
                      % (big, detail if blamed == "G-T5" else ""))

    if kv.get("roi_mode") == "marker":
        ok = (kv.get("roi_pairs_seen_total", 0)
              >= kv.get("roi_skip", 0) + kv.get("roi_count", 1)
              and kv.get("roi_complete", 0) == 1)
        why6 = "pairs_seen=%s skip=%s count=%s complete=%s" % (
            kv.get("roi_pairs_seen_total"), kv.get("roi_skip"),
            kv.get("roi_count"), kv.get("roi_complete"))
    else:
        ok = (kv.get("instructions_total", 0) > kv.get("roi_end", 0)
              and kv.get("roi_complete", 0) == 1)
        why6 = "instructions_total=%s roi_end=%s" % (
            kv.get("instructions_total"), kv.get("roi_end"))
    g["G-T6"] = _gate(bool(ok) and blamed != "G-T6",
                      why6 + (detail if blamed == "G-T6" else ""))
    return g


def build_manifest(trace_dir, trace_id, wl_id, wl, kv, stats, verify_rc, extra,
                   verify_out=None):
    """Merge everything into the plan section 0.4 manifest.

    extra: binary_path, plugin_so_sha256, qemu_plugin_header_sha256,
    source_hashes, workload (build info), qemu, exit_code, wall_s,
    determinism, repo, timestamps.
    """
    files = {"trace": "trace.tlt.zst", "pcs": "pcs.csv",
             "counts": "plugin_counts.kv", "stats": "stats.json",
             "log": "capture.log"}
    trace_path = os.path.join(trace_dir, files["trace"])
    n_unsup, breakdown = unsupported(kv)
    m = {
        "schema_version": 1,
        "trace_id": trace_id,
        "workload_id": wl_id,
        "roi_id": "%s_s%d_c%d" % (wl["roi"]["mode"], wl["roi"].get("skip", 0),
                                  wl["roi"].get("count", 1)),
        "format": {"container": "zstd",
                   "format_version": kv.get("format_version", 1),
                   "header_bytes": 64, "record_bytes": 16, "line_bytes": 64},
        "files": files,
        "hashes": {
            "trace_sha256": sha256_file(trace_path),
            "trace_bytes": os.path.getsize(trace_path),
            "payload_fnv1a64": kv.get("payload_fnv1a64"),
            "pcs_sha256": sha256_file(os.path.join(trace_dir, files["pcs"])),
            "binary_sha256": sha256_file(extra["binary_path"]),
            "inputs": [{"path": p, "sha256": sha256_file(p)}
                       for p in wl["inputs"]],
            **extra.get("source_hashes", {}),
            "plugin_so_sha256": extra["plugin_so_sha256"],
            "qemu_plugin_header_sha256": extra["qemu_plugin_header_sha256"]},
        "workload": extra["workload"],
        "qemu": extra["qemu"],
        "isa": "x86_64", "abi": "linux-user", "page_shift": 12,
        "address_kind": "guest_va", "thread_id": 0, "single_thread": True,
        "roi": {"mode": kv.get("roi_mode"), "roi_skip": kv.get("roi_skip"),
                "roi_count": kv.get("roi_count"),
                "roi_start": kv.get("roi_start"), "roi_end": kv.get("roi_end"),
                "pairs_seen_total": kv.get("roi_pairs_seen_total"),
                "first_instruction_seq": kv.get("roi_first_instruction_seq"),
                "last_instruction_seq": kv.get("roi_last_instruction_seq"),
                "instructions_in_roi": stats.get("instructions_in_roi"),
                "complete": bool(kv.get("roi_complete", 0)),
                "supported": n_unsup == 0},
        "records": {k: kv.get("records_" + k, 0)
                    for k in ("total", "mem", "fence", "syscall", "escape",
                              "roi_begin", "roi_end")},
        "process": {"instructions_total": kv.get("instructions_total"),
                    "exit_code": extra["exit_code"], "wall_s": extra["wall_s"],
                    "vcpus_multi_seen": kv.get("vcpus_multi_seen"),
                    "pc_table_rows": kv.get("pc_table_rows"),
                    "pc_rebytes": kv.get("pc_rebytes")},
        # The plugin's own account of whether its output is sound.  All three
        # counters must be 0; `udata_after_inline` is not a verdict but the
        # record of which callback order this QEMU build used, which is the
        # only thing that makes an instruction_seq reproducible across builds.
        "plugin_self_witness": {
            "udata_after_inline": kv.get("udata_after_inline"),
            "calib_late": kv.get("calib_late"),
            "seq_backward": kv.get("seq_backward"),
            "access_shift_overflow": kv.get("access_shift_overflow")},
        "census": {
            "by_class": {c: kv.get("class_" + c, 0)
                         for c in ("plain", "lock", "xchg_mem", "fence",
                                   "nt_store", "rep_string", "syscall")},
            "fence_by_type": {"l": kv.get("fence_l", 0),
                              "m": kv.get("fence_m", 0),
                              "s": kv.get("fence_s", 0)},
            "syscalls_in_roi": {k[len("syscall_"):]: v for k, v in kv.items()
                                if k.startswith("syscall_")},
            "mmap_file_in_roi": kv.get("mmap_file_in_roi", 0),
            "unsupported_in_roi": n_unsup,
            "unsupported_breakdown": breakdown},
        "size_hist": {str(1 << s): kv.get("size_%d" % (1 << s), 0)
                      for s in range(8)},
        "op_counts": {"R": kv.get("op_r", 0), "W": kv.get("op_w", 0)},
        "stats_summary": {k: v for k, v in stats.items()
                          if not isinstance(v, (list, dict))},
        "gates": gates(kv, stats, verify_rc, wl["expect"],
                       extra.get("determinism"), verify_out),
        "determinism": extra.get("determinism") or {"checked": False},
        "expect": wl["expect"],           # verbatim from the frozen table
        "repo": extra["repo"],
        "timestamps": extra["timestamps"],
    }
    return m
