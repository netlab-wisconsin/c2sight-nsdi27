import csv
import json
import shutil

import pytest

import sf


def test_replay(tmp_path):
    for table, field in ((sf.KNEE, "latency_ns_mean"), (sf.PRESSURE, "p50_ns")):
        target = tmp_path / table
        target.parent.mkdir(parents=True)
        shutil.copyfile(sf.ROOT / table, target)
        rows = sf.read_rows(target)
        for row in rows:
            if table == sf.KNEE or (row["ring_lines"] == "1024" and row["victim_owner"] == "host"
                                    and row["campaign_kind"] == "normal" and row["press_site"] == "home"
                                    and row["row"] in sf.PROBES):
                row[field] = "-1"
        with target.open("w", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)
    report = sf.analyze(tmp_path)
    json.dumps(report, allow_nan=False)
    assert len(report["knee"]) == 13
    assert report["knee"][-1]["latency_ns_mean"] == pytest.approx(225.99)
    assert report["pressure_points"] == 64 and report["dropped"] == 17
    curves = report["pressure"]
    assert sum(p["n_samples"] for c in curves.values() for p in c) == 40158486
    for line, same, diff in (("interD_c/lookup", 4.13, 0.11), ("interD_c/alloc", 8.16, -0.27),
                             ("interCD_c/lookup", 2.76, 0.03), ("interCD_c/alloc", 8.84, -0.05)):
        for rel, expected in (("same", same), ("diff", diff)):
            assert max(curves[f"{line}/{rel}"], key=lambda p: p["press_bytes_per_s"])["added_ns"] == expected
    for table, field in ((sf.KNEE, "latency_ns_mean"), (sf.PRESSURE, "p50_ns")):
        actual = sf.read_rows(tmp_path / table)
        frozen = sf.read_rows(sf.ROOT / table)
        assert [float(r[field]) for r in actual] == pytest.approx([float(r[field]) for r in frozen])


def test_cells():
    rows = sf.read_rows(sf.RAW / "sf_knee.csv")
    with pytest.raises(ValueError, match="Incomplete"):
        sf.reduce_knee(rows[:-1])
    with pytest.raises(ValueError, match="Invalid knee"):
        sf.reduce_knee(rows + rows[:1])
    points = sf.reduce_knee(rows)
    frozen = sf.read_rows(sf.ROOT / sf.KNEE)
    frozen[0]["latency_ns_mean"] = "0"
    with pytest.raises(ValueError, match="Frozen"):
        sf.update(frozen, sf.KNEE, points, True)


def test_samples():
    assert sf.quartiles({1000: 1, 2000: 1, 3000: 20}) == [3, 3, 3]
    rows = sf.read_rows(sf.RAW / "sf_pressure.csv")
    rows[0]["probe_samples"] = "1"
    with pytest.raises(ValueError, match="Sample count"):
        sf.reduce_pressure(rows)
