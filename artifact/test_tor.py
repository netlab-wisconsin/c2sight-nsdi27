import json
import shutil

import pytest

import tor


def test_tor_renderer_tables(tmp_path):
    paths = [tor.HOST, *(tor.PLOTS / f"breakdown/path{p}/data/tor_residency.csv" for p in ("13", "24"))]
    for path in paths:
        (tmp_path / path).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(tor.ROOT / path, tmp_path / path)
    report = tor.analyze(tmp_path)
    json.dumps(report, allow_nan=False)
    assert report["requester"]["P3/RdShared"]["R_req_ns"] == 197.526
    assert report["requester"]["P1/RdCurr"]["R_req_ns"] == 56.526
    assert sum(p["reps"] for p in report["host_reads"].values()) == 316
    assert report["local_minus_remote_gb_s"]["31"] == 38.293
    assert len(report["excluded_below_0.9_l3_misses_per_line"]) == 8
    for path in paths:
        assert len(tor.read(tmp_path / path)) == len(tor.read(tor.ROOT / path))


@pytest.mark.parametrize("filename,reduce", [
    ("tor_reads.csv", tor.residency), ("tor_host.csv", tor.selfload)])
def test_missing_duplicate(filename, reduce):
    rows = tor.read(tor.RAW / filename)
    with pytest.raises(ValueError):
        reduce(rows[1:])
    with pytest.raises(ValueError):
        reduce(rows[1:] + rows[1:2])


@pytest.mark.parametrize("filename,key,value", [
    ("tor_reads.csv", "uncore_ghz", "2.4"),
    ("tor_reads.csv", "gate_ins_req", "0"),
    ("tor_reads.csv", "occ_req", "999"),
    ("tor_host.csv", "achieved_total_gib_s", "999"),
    ("tor_host.csv", "solo_l3_miss_per_hop", "0.1"),
])
def test_changed_measurement(monkeypatch, filename, key, value):
    original = tor.read

    def altered(path):
        rows = original(path)
        if path.name == filename:
            rows[0][key] = value
        return rows

    monkeypatch.setattr(tor, "read", altered)
    with pytest.raises(ValueError):
        tor.analyze()
