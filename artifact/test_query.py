"""Offline checks for the Table 1 planner. Build bin/line_state_plan_test first."""
import json
import subprocess
import sys

import pytest

import query


def test_default_pair(monkeypatch):
    def refuse(*args, **kwargs):
        pytest.fail("Python path invoked an external program")

    monkeypatch.setattr(subprocess, "Popen", refuse)
    report = query.analyze()
    assert json.loads(json.dumps(report)) == query.analyze()
    assert report["status"] == "planned"
    assert report["measurement_status"] == "rejected"
    assert report["changed_field"] == "state"
    assert report["fixed_fields"] == dict(home="LS", holder="RS", requester="CXL", operation="RdCurr")
    left, right = report["matrix"]
    assert [left["cell_id"], right["cell_id"]] == ["D019", "D025"]
    assert left["steps"] == ["FLUSH", "REMOTE_STORE"]
    assert right["steps"] == ["FLUSH", "SOURCE_LOAD"]
    assert left["coverage_metadata"]["recent_coverage"] == "missing_recent"


def test_other_operation():
    report = query.analyze("S1.S0_M.CXL_R-nc", "S1.S0_M.CXL_R-shared")
    assert report["changed_field"] == "operation"
    left, right = report["matrix"]
    assert left["steps"] == right["steps"]
    assert right["coverage_metadata"]["recent_sources"]
    assert report["measurement_status"] == "rejected"


@pytest.mark.parametrize("right", [
    "S1.S0_M.CXL_R-nc",       # no difference
    "S1.S0_E.CXL_R-shared",   # two differences
    "S1.S0_E.CXL_R-bad",      # unknown operation
    "S1.S0_I.CXL_R-nc",       # no holder
    "S1.S1_M.CXL_R-nc",       # local to home
])
def test_bad_pair(right):
    with pytest.raises(ValueError):
        query.analyze(right=right)


def test_corrupt_coverage(monkeypatch):
    rows = query.matrix.coverage_rows()
    rows[24] = rows[18]
    monkeypatch.setattr(query.matrix, "coverage_rows", lambda: rows)
    with pytest.raises(ValueError, match="inconsistent coverage"):
        query.analyze()


def test_cli(tmp_path):
    cmd = [sys.executable, query.__file__, "--pair", "S1.S0_M.CXL_R-shared"]
    data = subprocess.check_output([*cmd, "S1.S0_E.CXL_R-shared"], cwd=tmp_path)
    assert [arm["cell_id"] for arm in json.loads(data)["matrix"]] == ["D020", "D026"]
    bad = subprocess.run([*cmd, "S1.S0_E.CXL_R-nc"], cwd=tmp_path, capture_output=True)
    assert bad.returncode == 2 and b"exactly one changed field" in bad.stderr
    assert not bad.stdout


def test_c_plan():
    report = query.analyze()
    query.check_c(report)
    report["matrix"][0]["steps"].reverse()
    with pytest.raises(ValueError, match="C plan mismatch"):
        query.check_c(report)


def test_gates_override_original_labels():
    arms = query.analyze()["matrix"] + query.analyze("S1.S0_M.CXL_R-shared", "S1.S0_E.CXL_R-shared")["matrix"]
    rows = [a["measurement"] for a in arms]
    assert [r["unmatched_pairs"] for r in rows] == [3, 5, 10, 6]
    assert [r["historical_quotable"] for r in rows] == [1, 0, 1, 0]
    assert all(r["quotable"] == 0 and r["n_pairs"] == 150 and "G_WINDOW_NULL" in r["gate_flags"] for r in rows)


def test_missing_data():
    report = query.analyze("S1.S0_M.CXL_R-owned", "S1.S0_E.CXL_R-owned")
    assert report["measurement_status"] == "missing_data"
    assert all("measurement" not in arm for arm in report["matrix"])


@pytest.mark.parametrize("mutation,reason", [
    ("duplicate", "Duplicate"), ("missing", "Missing"), ("columns", "columns"), ("count", "summary mismatch")
])
def test_replay_corruption(tmp_path, mutation, reason):
    source = "query_source.json"
    windows = "query_windows.csv"
    (tmp_path / source).write_bytes((query.RAW / source).read_bytes())
    lines = (query.RAW / windows).read_text().splitlines()
    if mutation == "duplicate":
        lines.append(lines[1])
    elif mutation == "missing":
        del lines[1:4]
    elif mutation == "columns":
        lines[0] = lines[0].replace("raw_count", "count")
    else:
        fields = lines[2].split(",")
        fields[4] = str(int(fields[4]) + 100)
        lines[2] = ",".join(fields)
    (tmp_path / windows).write_text("\n".join(lines))
    with pytest.raises(ValueError, match=reason):
        query.replay(tmp_path, query._catalog())
