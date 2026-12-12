"""Regression tests for strict verification, replay, and stale outputs."""
import json

import pytest

import differential
import run
import workflows


def test_missing_report(tmp_path):
    with pytest.raises(FileNotFoundError):
        run.verify(tmp_path)


def test_reference_and_wrong_run(tmp_path):
    assert run.execute("figure", "1", tmp_path) == 0
    run.verify(tmp_path, "1")
    with pytest.raises(ValueError, match="Expected all"):
        run.verify(tmp_path, "all")
    report = tmp_path / "coverage.json"
    data = json.loads(report.read_text())
    for key, value in (("version", "stale"), ("panels", {}), ("command", "bad")):
        report.write_text(json.dumps({**data, key: value}))
        with pytest.raises(ValueError):
            run.verify(tmp_path)
    report.write_text(json.dumps(data))
    (tmp_path / "REPORT.md").write_text("stale")
    with pytest.raises(ValueError):
        run.verify(tmp_path)


def test_recomputed_table_required(tmp_path, monkeypatch):
    entry = workflows.prepare("differential", tmp_path)
    assert len(entry["tables"]) == 8
    table = tmp_path / "derived" / next(iter(entry["tables"]))
    table.write_text("wrong")
    with pytest.raises(ValueError, match="Changed table"):
        workflows.prepare("differential", tmp_path, verify=True)
    table.unlink()
    with pytest.raises(FileNotFoundError):
        run.render(tmp_path / "pressure", tmp_path, "pressure", [], {"differential": entry})
    monkeypatch.setattr(differential, "analyze", lambda work: {})
    with pytest.raises(ValueError, match="did not write"):
        workflows.prepare("differential", tmp_path)


@pytest.mark.parametrize("field,bad", [("rep", "5"), ("imc_rel", "wrong"), ("pass_id", "wrong"),
                                       ("delta_latency_ns", "nan")])
def test_invalid_imc_input(monkeypatch, field, bad):
    original = differential.read_rows

    def corrupt(path):
        rows = original(path)
        if path.name == "imc_base.csv":
            rows[0][field] = bad
        return rows

    monkeypatch.setattr(differential, "read_rows", corrupt)
    with pytest.raises(ValueError):
        differential.analyze()


def test_registry():
    for name, jobs in workflows.REDUCERS.items():
        tables = set(workflows.TABLES[name])
        used = set()
        for job in jobs:
            matching = tables.intersection(run.REGISTRY["jobs"][job]["inputs"])
            assert matching
            used.update(matching)
        assert used == tables
    assert sum(1 for _ in run.panels("all", None)) == 38


@pytest.mark.parametrize("name", ["ws", "replacement"])
def test_other_checks(name, tmp_path):
    result = workflows.prepare(name, tmp_path)
    assert result == workflows.prepare(name, tmp_path, verify=True)
