"""Unit test for tlt_expect_check.compare(): the strict pre-registration
comparator of trace sheet section 11.18.

The one property that matters: an `expect` key the comparator does not know
lands in `unhandled`, never in a silently-passing cell.  No hardware, no root,
no trace files.  Run with:

    PYTHONPATH=python python3 -m pytest tests/unit/test_tlt_expect_check.py -q
"""
import importlib.util, pathlib, sys
ROOT = pathlib.Path(__file__).resolve().parents[2]
PKG = ROOT / "python/experiments/track_less_trace_sim"
sys.path.insert(0, str(PKG))


def load(name):
    spec = importlib.util.spec_from_file_location(name, PKG / f"{name}.py"); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


def manifest(**over):
    m = {"records": {"mem": 8192}, "op_counts": {"R": 4096, "W": 4096},
         "size_hist": {"1": 4096, "8": 4096, "16": 0, "32": 0},
         "stats_summary": {"unique_lines_64b": 4097, "footprint_bytes": 262208},
         "census": {"unsupported_in_roi": 0, "syscalls_in_roi": {"96": 6}},
         "gates": {"G-T4": {"pass": False}}}
    m.update(over)
    return m


def test_every_registered_key_is_handled_and_judged():
    E = load("tlt_expect_check")
    W = load("tlt_workloads")
    keys = set()
    for wl in W.WORKLOADS.values():
        keys |= set(wl["expect"])
    # one synthetic manifest that carries a value for every key the table uses
    m = manifest(census={"unsupported_in_roi": 0, "syscalls_in_roi": {"96": 6, "9": 1, "11": 1}})
    expect = {k: {"records_mem": 8192, "op_r": 4096, "op_w": 4096, "size_8": 4096, "size_1": 4096,
                  "unique_lines_64b": 4097, "footprint_bytes": 262208, "unsupported": 0,
                  "covers_max_cache": False, "syscalls_only": [96, 228, 9, 11], "syscalls_max": 8,
                  "syscalls_addr_space": "ge1"}[k] for k in keys}
    cells, unhandled = E.compare(expect, m)
    assert unhandled == []
    assert {c["key"] for c in cells} == keys
    assert all(c["pass"] for c in cells)


def test_unknown_key_is_unhandled_not_a_pass():
    E = load("tlt_expect_check")
    cells, unhandled = E.compare({"records_mem": 8192, "no_such_key": 1}, manifest())
    assert unhandled == ["no_such_key"]
    assert [c["key"] for c in cells] == ["records_mem"]
    # an unknown VALUE form of a known key is unhandled too, not a pass
    cells, unhandled = E.compare({"syscalls_addr_space": "eq2"}, manifest())
    assert unhandled == ["syscalls_addr_space='eq2'"] and cells == []


def test_misses_are_reported_as_misses():
    E = load("tlt_expect_check")
    cells, unhandled = E.compare(
        {"footprint_bytes": 262144, "unsupported": "gt0", "syscalls_addr_space": "ge1",
         "syscalls_max": 5, "syscalls_only": [228]}, manifest())
    assert unhandled == []
    verdict = {c["key"]: c["pass"] for c in cells}
    assert verdict == {"footprint_bytes": False, "unsupported": False, "syscalls_addr_space": False,
                       "syscalls_max": False, "syscalls_only": False}
    assert next(c for c in cells if c["key"] == "footprint_bytes")["got"] == 262208
