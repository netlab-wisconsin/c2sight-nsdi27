import json
import pytest

import device


def test_reads():
    report = device.analyze()
    json.dumps(report, allow_nan=False)
    assert report["measurements"] == 24
    assert report["groups"] == 8
    for path, expected in (("P1", [50.6, 8.6]), ("P3", [50.5, 8.6])):
        assert [round(report["reads"][f"{path}/shard/{op}"]["gbs_median"], 1)
                for op in ("RdCurr", "RdShared")] == expected


@pytest.mark.parametrize("column,value", [
    ("valid", "0"), ("gate", "G_OPS"), ("rc", "1"), ("active_s", "nan"),
    ("completed_ops", "1"), ("gb_s", "1"), ("ports", "1"), ("placement", "split"),
    ("rung_mops", "50"), ("op", "rd_owned"), ("window_bytes", "4096"),
])
def test_bad_repetition(column, value):
    rows = device.read_rows(device.READS)
    rows[0][column] = value
    with pytest.raises(ValueError):
        device.reduce_reads(rows)


def test_missing_or_duplicate():
    rows = device.read_rows(device.READS)
    with pytest.raises(ValueError, match="Missing"):
        device.reduce_reads(rows[1:])
    with pytest.raises(ValueError, match="Duplicate"):
        device.reduce_reads(rows + rows[:1])


def test_frozen_mismatch(tmp_path, monkeypatch):
    source = device.ROOT / device.TABLE
    copy = tmp_path / device.TABLE
    copy.parent.mkdir(parents=True)
    copy.write_text(source.read_text().replace("50.582537385431735", "0"))
    monkeypatch.setattr(device, "ROOT", tmp_path)
    with pytest.raises(ValueError, match="Frozen device gbs_median"):
        device.analyze()


def test_renderer_copy(tmp_path):
    source = device.ROOT / device.TABLE
    original = source.read_bytes()
    copy = tmp_path / device.TABLE
    device.analyze(tmp_path)
    assert not copy.exists()
    copy.parent.mkdir(parents=True)
    altered = original.replace(b"8.507716024340773", b"99")
    copy.write_bytes(altered.replace(b"50.582537385431735", b"0"))
    device.analyze(tmp_path)
    assert copy.read_text() == altered.decode().replace("\r\n", "\n")
    assert source.read_bytes() == original
    copy.unlink()
    copy.symlink_to(source)
    with pytest.raises(ValueError, match="isolated"):
        device.analyze(tmp_path)
