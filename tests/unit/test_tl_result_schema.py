"""Pin `tl_sim`'s frozen long-form result.csv and its run-artifact set.

The schema is long-form on purpose (ds section 7.3): a new module instance adds
ROWS, never columns. That only holds if the 21 columns, the unit vocabulary and
the "an empty value always carries a gate" rule are pinned from outside the C
source -- otherwise a metric that silently stops being emitted, or a value that
quietly becomes 0 instead of blank, looks exactly like a result.

pytest only. No numpy, no pandas -- tests/unit must pass on a laptop with a
fresh clone (tests/unit/README.md).
"""

import csv
import json
import pathlib
import subprocess

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
BIN = REPO / "bin/tl_sim"
PROFILE = "src/experiments/track_less_trace_sim/profiles/v1_ideal"

pytestmark = pytest.mark.skipif(not BIN.exists(), reason="bin/tl_sim is not built (run `make tl_sim`)")

HDR = ("schema_version,run_id,workload_id,roi_id,policy,device_cache_bytes,issue_clock,issue_rate_num,"
       "issue_rate_den,issue_rate_unit,uncore_clock_hz,home,window,socket,instance,txn_class,metric,value,"
       "unit,evidence,gate_flags").split(",")
UNITS = {"count", "count/Maccess", "count/s", "count/uncore_cycle", "entries", "entries*uncore_cycle",
         "uncore_cycles", "ns", "bytes", "fraction"}


def run_small(tmp_path):
    out = tmp_path / "run"
    r = subprocess.run([str(BIN), "--profile", PROFILE,
                        "--trace-synth", "R 0x1000 8\\nW 0x1040 64\\nR 0x1000 8",
                        "--policy", "c", "--home", "LS", "--cache-bytes", "65536",
                        "--rate", "400000000", "--out-dir", str(out)],
                       cwd=REPO, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr + r.stdout
    return out


def test_result_header_and_units(tmp_path):
    out = run_small(tmp_path)
    with open(out / "result.csv", newline="") as f:
        rd = csv.DictReader(f)
        assert rd.fieldnames == HDR, rd.fieldnames
        rows = list(rd)
    assert rows, "no rows"
    for r in rows:
        assert r["schema_version"] == "1" and r["evidence"] == "model" and r["unit"] in UNITS, r
        assert r["window"] in ("issue", "issue_drain") and r["socket"] in ("LS", "RS", "all", "na"), r
        assert r["issue_rate_unit"] == "access/s" and r["uncore_clock_hz"] == "2400000000", r
        if r["value"] == "":
            assert r["gate_flags"], r
    metrics = {r["metric"] for r in rows}
    for m in ("issued_accesses.count", "completed_accesses.count", "sf_lookup.count", "sf_insert.count",
              "sf_live.mean", "sf_live.peak", "sf_live.end", "dir_lookup.count", "imc_read.count",
              "imc_write.count", "tor_live.mean", "tor_residency.mean", "access_latency.mean",
              "issue_duration", "drain_duration"):
        assert m in metrics, m


def test_drain_window_conserves(tmp_path):
    out = run_small(tmp_path)
    rows = list(csv.DictReader(open(out / "result.csv", newline="")))
    g = {(r["window"], r["socket"], r["metric"]): r["value"]
         for r in rows if r["instance"] == "" and r["txn_class"] == "" and r["unit"] == "count"}
    assert g[("issue_drain", "na", "issued_accesses.count")] == "3"
    assert g[("issue_drain", "na", "completed_accesses.count")] == "3"
    gates = json.load(open(out / "raw/gates.json"))
    assert {x["gate"] for x in gates} == set(range(1, 12)), gates
    assert all(x["pass"] for x in gates if x["gate"] in (2, 3, 4, 6, 7, 10)), gates


def test_raw_artifacts_present(tmp_path):
    out = run_small(tmp_path)
    for f in ("manifest.json", "result.csv", "report.txt", "raw/host_profile.json", "raw/modules.csv",
              "raw/flows.json", "raw/parameter_sources.json", "raw/gates.json", "raw/module_counters.csv",
              "raw/trace_manifest.json"):
        assert (out / f).exists(), f
    m = json.load(open(out / "manifest.json"))
    for k in ("git_sha", "argv", "profile_id", "modules_hash", "host_kv_hash", "flows_hash", "trace_hash",
              "ticks_per_cycle", "uncore_clock_hz", "latency_rounding", "issue_clock", "issue_width",
              "t_issue_end_tick", "t_drain_end_tick", "peak_events_live", "peak_rss_kb", "wall_time_s",
              "incomplete", "assumptions"):
        assert k in m, k
    assert m["ticks_per_cycle"] == 1024 and m["uncore_clock_hz"] == 2400000000
    assert m["ideal_device"] is True and m["incomplete"] is False
    assert m["initial_host_private_state"] == "I"


def test_flows_json_is_the_table_the_run_walked(tmp_path):
    out = run_small(tmp_path)
    fl = json.load(open(out / "raw/flows.json"))
    assert fl["schema_version"] == 1
    ids = {f["flow_id"] for f in fl["flows"]}
    assert {"rdshared_near", "rdshared_far", "wowrinvf_near", "sf_recall_near", "llc_wb_far"} <= ids
    for f in fl["flows"]:
        for k in ("flow_id", "match", "nodes", "edges", "completion_conditions", "sources"):
            assert k in f, (f.get("flow_id"), k)
        # D8: a device fill never writes the home's in-memory directory
        if f["flow_id"].startswith(("rdshared", "rdown", "rdcurr")):
            acts = {a for n in f["nodes"] for a in n["actions"]}
            assert "dir_update" not in acts, f["flow_id"]


def test_the_two_windows_are_independent(tmp_path):
    """The issue window is a prefix of issue_drain, never a copy of it.

    `drain_duration` in the issue window has NO value -- the drain has not
    happened yet -- and ds section 5.1 says an unknown is written blank with a
    gate, never as a zero that reads like a measurement.
    """
    out = run_small(tmp_path)
    rows = list(csv.DictReader(open(out / "result.csv", newline="")))
    dur = {r["window"]: (r["value"], r["gate_flags"]) for r in rows if r["metric"] == "drain_duration"}
    assert dur["issue"][0] == "" and dur["issue"][1], dur
    assert float(dur["issue_drain"][0]) > 0, dur
    iss = {r["window"]: r["value"] for r in rows if r["metric"] == "issue_duration"}
    assert float(iss["issue"]) == float(iss["issue_drain"]) > 0, iss
