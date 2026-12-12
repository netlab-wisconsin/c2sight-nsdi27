"""Unit test for the track_less_trace_sim pre-registration table and gates.

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 7 Step 1.
No hardware, no root, standard library only.  Run with:

    PYTHONPATH=python python3 -m pytest tests/unit/test_tlt_manifest.py -q
"""
import importlib.util, pathlib
ROOT = pathlib.Path(__file__).resolve().parents[2]
PKG = ROOT / "python/experiments/track_less_trace_sim"
def load(name):
    spec = importlib.util.spec_from_file_location(name, PKG / f"{name}.py"); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m

def test_unsupported_counts_every_class_and_bad_syscalls():
    M = load("tlt_manifest")
    kv = {"class_lock": 2, "class_xchg_mem": 0, "class_nt_store": 1, "class_rep_string": 0, "records_fence": 3,
          "mmap_file_in_roi": 0, "syscall_96": 6, "syscall_0": 1, "syscall_9": 2}
    n, why = M.unsupported(kv)
    assert n == 2 + 1 + 3 + 1 and why["syscall_0"] == 1 and "syscall_96" not in why and "syscall_9" not in why

def test_gates_shape_and_verdicts():
    M = load("tlt_manifest")
    kv = {"class_lock": 0, "class_xchg_mem": 0, "class_nt_store": 0, "class_rep_string": 0, "records_fence": 0, "mmap_file_in_roi": 0,
          "roi_mode": "marker", "roi_skip": 1, "roi_count": 1, "roi_pairs_seen_total": 2, "roi_complete": 1, "instructions_total": 10}
    stats = {"footprint_bytes": 64 << 20, "size_hist": {"32": 0, "64": 0, "128": 0}}
    g = M.gates(kv, stats, verify_rc=0, expect={"unsupported": 0}, determinism=None)
    assert set(g) == {"G-T1", "G-T2", "G-T3", "G-T4", "G-T5", "G-T6"}
    assert all(g[k]["pass"] for k in ("G-T1", "G-T2", "G-T5", "G-T6")) and g["G-T4"]["pass"] and g["G-T3"]["pass"] is None
    g = M.gates(dict(kv, class_lock=5), stats, 0, {"unsupported": 0})
    assert g["G-T2"]["pass"] is False and "lock" in g["G-T2"]["why"]
    g = M.gates(kv, stats, verify_rc=1, expect={})
    assert g["G-T1"]["pass"] is False

def test_workloads_table_is_complete():
    W = load("tlt_workloads").WORKLOADS
    for wid, w in W.items():
        assert set(w) >= {"build", "binary", "argv", "inputs", "roi", "expect"}, wid
        assert w["roi"]["mode"] in ("marker", "count")
        if w["roi"]["mode"] == "marker": assert w["roi"]["count"] >= 1
    assert {"synth_scan2_1k", "synth_hotcold_4k", "stream_copy_small", "stream_copy_large", "stream_iter_small",
            "stream_iter_large", "stream_triad_large", "gapbs_pr_g16", "gapbs_pr_g20", "gapbs_bfs_g20"} <= set(W)
    assert W["gapbs_bfs_g20"]["expect"]["unsupported"] == "gt0"     # pre-registered: atomics expected
