import importlib.util
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
P = ROOT / "python/experiments/host_ntw"

def load(name):
    spec = importlib.util.spec_from_file_location(name, P / name)
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m

def row(phase="bw_matched", **kw):
    r = {k:"NA" for k in load("reduce_path12_ntw.py").REQUIRED}
    r.update(schema_version="1", campaign="path12_host_ntw", case_id="x", attempt="1",
      phase=phase, path="P1_M", profile="main", rep="1", home_node="1", issuer_cpus="48",
      holder_cpus="32", threads="1", holders="1", window_bytes="1024", holder_bytes="1024",
      op_bytes="64", fence_kind="sfence", fence_interval_bytes="4096", rounds="50",
      completed_ops=str(50*1024//64), samples="NA", active_s="1", setup_s="0", wall_s="1",
      duty="1", stored_gbs="10", stored_gibs="9", mops="1", wall_gbs="10", raw_p25_ns="NA",
      raw_p50_ns="NA", raw_p75_ns="NA", raw_p95_ns="NA", raw_p99_ns="NA", raw_mean_ns="NA",
      frame_p50_ns="NA", p25_ns="NA", p50_ns="NA", p75_ns="NA", p95_ns="NA", p99_ns="NA",
      mean_ns="NA", valid="1", gate_failures="NA", limiter="NA", source_dir=".")
    r.update(kw); return r

def test_registered_matrix_is_75_cells():
    assert len(load("run_path12_ntw.py").make_cells()) == 75

def test_reducer_rejects_duplicate_or_missing_coverage():
    m = load("reduce_path12_ntw.py")
    bad = row(completed_ops="1")
    try: m.require_row(bad)
    except ValueError as e: assert "each line once" in str(e)
    else: assert False

def test_reducer_flags_spread_and_requires_three_reps():
    m = load("reduce_path12_ntw.py")
    rows = [row(rep=str(i), stored_gbs=str(x)) for i, x in enumerate((10, 10, 12), 1)]
    assert m.reduce(rows)[0]["needs_extra_reps"]
