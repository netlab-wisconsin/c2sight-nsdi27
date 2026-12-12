"""`build_profile.py` must emit the frozen ds s7.3 schema, take every number
from a named source (never from its own head), and keep the two profiles
identical except for the two device-side rows.

The reproducibility case is the load-bearing one: the checked-in profile is the
simulator's frozen input, so a segment that moved upstream must fail HERE, when
the builder is re-run, and not silently later inside a result.csv.

pytest only. No numpy, no pandas -- tests/unit must pass on a laptop with a
fresh clone (tests/unit/README.md).
"""

import csv
import json
import pathlib
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[2]
PROF = REPO / "src/experiments/track_less_trace_sim/profiles"
BUILDER = "python/experiments/track_less_trace_sim/build_profile.py"
COLS = ("module_id,socket,instance,queue_group,service_kind,operation,latency_value,latency_unit,"
        "source_clock_hz,enqueue_interval_cycles,dequeue_interval_cycles,evidence,source_path,source_key,"
        "notes").split(",")


def rows(name):
    with open(PROF / name / "modules.csv", newline="") as f:
        r = csv.DictReader(f)
        assert r.fieldnames == COLS, r.fieldnames
        return list(r)


def test_build_is_reproducible(tmp_path):
    # the arguments the checked-in profiles were BUILT with, so host_profile.kv
    # can be compared too -- its values decide every per-CHA and per-iMC row of
    # a result.csv, and without this they can be hand-edited unnoticed
    out = subprocess.run([sys.executable, BUILDER, "--out", str(tmp_path),
                          "--n-cha", "32", "--n-imc", "8"],
                         cwd=REPO, capture_output=True, text=True)
    assert out.returncode == 0, out.stderr
    for name in ("v1_ideal", "v1_dcoh"):
        for f in ("modules.csv", "host_profile.kv", "parameter_sources.json"):
            a = (tmp_path / name / f).read_text()
            b = (PROF / name / f).read_text()
            assert a == b, f"{name}/{f} drifted from the checked-in copy: rebuild and review"


def test_every_row_has_a_source_or_is_assumed_unknown():
    for name in ("v1_ideal", "v1_dcoh"):
        for r in rows(name):
            assert r["evidence"] in ("measured", "derived", "assumed", "unknown"), r
            if r["evidence"] in ("measured", "derived"):
                assert r["source_path"] and (REPO / r["source_path"]).exists(), r
                assert r["source_key"], r
            if r["service_kind"] == "queued":
                assert r["enqueue_interval_cycles"] == "1" and r["dequeue_interval_cycles"] == "1", r
                assert r["queue_group"], r
            else:
                assert r["enqueue_interval_cycles"] == "" and r["dequeue_interval_cycles"] == "", r
                assert r["queue_group"] == "", r


def test_the_numbers_come_from_the_segments_csv():
    seg = {}
    with open(PROF / "inputs/v1_segments.csv", newline="") as f:
        for r in csv.DictReader(f):
            seg.setdefault(r["bucket"], set()).add(r["ns"])
    want = {"host_ingress/prq": "22", "imc_read/read": "67", "imc_write/write": "30",
            "response_service/comp": "30", "cxl_d2h/cross": "45", "cxl_h2d/cross": "45",
            "upi_ls2rs/cross": "32", "upi_rs2ls/cross": "32", "data_fwd/fwd": "15",
            "extcmp/extcmp": "20", "dev_push/push": "56"}
    got = {f"{r['module_id']}/{r['operation']}": r["latency_value"]
           for r in rows("v1_ideal") if r["socket"] in ("both", "LS")}
    for k, v in want.items():
        assert got[k] == v, (k, got.get(k))
    assert "22" in seg["tor"] and "67" in seg["gdir"] and "45" in seg["link"]


def test_ideal_vs_dcoh_differ_only_on_device_rows():
    a = {(r["module_id"], r["operation"]): r for r in rows("v1_ideal")}
    b = {(r["module_id"], r["operation"]): r for r in rows("v1_dcoh")}
    assert a.keys() == b.keys()
    diff = {k for k in a if a[k]["latency_value"] != b[k]["latency_value"]}
    assert diff == {("dev_lookup", "lookup"), ("dev_install", "install")}, diff
    assert a[("dev_lookup", "lookup")]["latency_value"] == "0"
    assert b[("dev_lookup", "lookup")]["latency_value"] == "200"
    assert b[("dev_install", "install")]["latency_value"] == "125"


def test_clock_conflict_is_recorded_not_rescaled():
    ps = json.load(open(PROF / "v1_ideal" / "parameter_sources.json"))
    tor = [x for x in ps["anchors"] if x["kind"] == "tor_residency"]
    assert tor and all(x["source_clock_hz"] == 2300000000 and "2.4" in x["conflict"] for x in tor)
    # the raw ns are the file's own, unscaled
    assert any(abs(x["R_req_ns"] - 111.613) < 1e-9 for x in tor if x["flow_hint"] == "rdshared_near")


def test_host_kv_has_the_required_keys():
    kv = dict(line.split("=", 1)
              for line in (PROF / "v1_ideal" / "host_profile.kv").read_text().splitlines()
              if line and not line.startswith("#"))
    for k in ("n_cha_ls", "n_cha_rs", "n_imc_ls", "n_imc_rs", "cha_map", "cha_seed", "sf_set_map",
              "sf_sets", "sf_ways", "sf_replacement", "sf_seed", "llc_sets", "llc_ways",
              "llc_replacement", "page_map", "page_bytes", "page_seed", "pa_bits",
              "imc_map", "imc_interleave_bytes", "tor_capacity_mode", "transport_mode", "tor_pools",
              "dir_update_on_device_fill", "dir_clear_on_clean_evict", "evict_dst_dirty_near",
              "evict_dst_clean_near", "evict_dst_dirty_far", "evict_dst_clean_far",
              "recall_dirty_dst", "device_ways", "device_replacement", "predictor_entries",
              "promotion_threshold", "counter_max", "predictor_epoch_cycles",
              "predictor_epoch_clock", "sources"):
        assert k in kv, k
    assert kv["sf_sets"] == "2048" and kv["sf_ways"] == "24"
    assert kv["tor_capacity_mode"] == "unbounded"
    # D14: every replacement policy on the main line is LRU
    assert kv["sf_replacement"] == kv["llc_replacement"] == kv["device_replacement"] == "lru"
    # D8 (revised 2026-09-08, tl_smoke block C): far owned/wr-owned fills write the directory
    assert kv["dir_update_on_device_fill"] == "2" and kv["dir_clear_on_clean_evict"] == "0"
