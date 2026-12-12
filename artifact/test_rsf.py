import json
import shutil

import pytest

import rsf


def test_replay(tmp_path):
    target = tmp_path / rsf.DATA
    target.mkdir(parents=True)
    summary = rsf.analyze()
    json.dumps(summary, allow_nan=False)
    assert summary["primary_cells"] == 1060
    assert list(summary["table_rows"].values()) == [52, 62, 9, 6, 60]
    for name in summary["table_rows"]:
        (target / name).write_text("placeholder")
    assert rsf.analyze(tmp_path) == summary
    for name in summary["table_rows"]:
        assert (target / name).read_text() == (rsf.ROOT / rsf.DATA / name).read_text()
    assert [round(r["unpaced_p95_ratio"], 2) for r in summary["relative"][1:3]] == [1.26, 1.33]
    row = summary["unstable_16_mib"]
    assert (row["low"], row["high"], row["external_mean_mops"]) == (31, 9, 1023.3906)
    assert all(not c["ok"] for c in row["pilot_and_calibration"])


@pytest.mark.parametrize("change", ["duplicate", "missing", "column", "calibration", "gate", "mode"])
def test_bad_input(tmp_path, monkeypatch, change):
    for path in rsf.RAW.glob("rsf_*.csv"):
        shutil.copy(path, tmp_path)
    monkeypatch.setattr(rsf, "RAW", tmp_path)
    path = tmp_path / ("rsf_cal.csv" if change == "calibration" else "rsf_mean.csv")
    lines = path.read_text().splitlines()
    if change == "duplicate":
        lines[2] = lines[1]
    elif change == "missing":
        lines.pop()
    elif change == "column":
        lines[0] = lines[0].replace("sample_p95_ns", "wrong")
    elif change == "calibration":
        lines[1] = lines[1].replace("2766.87", "2750.87")
    elif change == "gate":
        lines[1] = lines[1].replace("0x2000", "0x18000")
    else:
        lines[1] = lines[1].replace(",613,", ",29,")
    path.write_text("\n".join(lines) + "\n")
    with pytest.raises(ValueError):
        rsf.analyze()


def test_refuse_alias(tmp_path):
    target = tmp_path / rsf.DATA
    target.mkdir(parents=True)
    name = "relative_load.csv"
    (target / name).symlink_to(rsf.ROOT / rsf.DATA / name)
    with pytest.raises(ValueError, match="overwrite"):
        rsf.analyze(tmp_path)
