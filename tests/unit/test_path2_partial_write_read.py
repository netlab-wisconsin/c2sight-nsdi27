import importlib.util
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
P = ROOT / "python/experiments/path2_partial_write_read"


def load(name):
    s = importlib.util.spec_from_file_location(name, P / name)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


def test_fixed_call_count_and_each_latency_arm_has_three_calls():
    m = load("run.py")
    cells = m.cells(20260912)
    lat = [x for x in cells if x["kind"] == "latency"]
    pmon = [x for x in cells if x["kind"] == "pmon"]
    assert len(lat) == 18
    assert len(pmon) == len(m.PASSES) * 6 * 3
    assert {a: sum(x["arm"] == a for x in lat) for a in m.ARMS} == {a: 3 for a in m.ARMS}


def test_wpq_pass_is_explicitly_unavailable_not_silently_zero():
    m = load("run.py")
    assert "imc_buffer" in m.UNAVAILABLE
    assert "imc_buffer" not in m.PASSES
