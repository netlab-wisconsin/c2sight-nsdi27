"""The review plan and its result checks must be testable without a rig."""
import csv
import json
import sys

import pytest

import device
import review_reads as review


def test_matrix(monkeypatch, capsys):
    monkeypatch.setattr(sys, "argv", ["driver", "--phase", "review", "--dry-run",
                                     "--bdf", "0000:ab:00.1"])
    review.driver.main()
    matrix = json.loads(capsys.readouterr().out)["matrix"]
    assert len(matrix) == 24
    assert {c["case_id"] for c in matrix} == {r["case_id"] for r in device.read_rows(device.READS)}
    for c in matrix:
        args = c["argv"]
        assert args[args.index("--dir") + 1] == "rd"
        assert args[args.index("--bdf") + 1] == "0000:ab:00.1"
        assert args[args.index("--target") + 1] == ("dram:1" if c["path"] == "P1" else "dram:0")
        assert "--allow-device-hdm" not in args and "--device-bias" not in args
        assert c["rounds"] == 50 and c["ports"] == 2


@pytest.mark.parametrize("extra", [[], ["--dry-run", "--reps", "1"],
                                    ["--dry-run", "--bdf", "0000:ab:00.0"]])
def test_invalid_invocation(monkeypatch, extra):
    monkeypatch.setattr(sys, "argv", ["driver", "--phase", "review", *extra])
    monkeypatch.setattr(review.driver.os, "geteuid", lambda: pytest.fail("reached hardware branch"))
    with pytest.raises(SystemExit) as error:
        review.driver.main()
    assert error.value.code == 2


def test_metadata_only(monkeypatch, capsys):
    monkeypatch.setattr(sys, "argv", ["driver", "--phase", "review", "--check-review-host",
                                     "--bdf", "0000:ab:00.1"])
    monkeypatch.setattr(review.driver, "review_host_issues", lambda bdf: ["no pages"])
    assert review.driver.main() == 1
    assert json.loads(capsys.readouterr().out)["issues"] == ["no pages"]


def test_result_validation(tmp_path):
    cells = [review.plan.complete_cell(c) for c in review.plan.cells("review")]
    manifest = dict(hostname="private-host", phase="review", status="complete", cells=cells, bmc_unchanged=True,
                    uncore_restore={k: dict(ok=True, expected="817", current="817") for k in ("0", "32")},
                    prefetch_restore_mismatches={},
                    reduction=dict(cells=24, valid=24, groups_with_three_valid_reps=8))
    path = tmp_path / "manifest.json"
    path.write_text(json.dumps(manifest))
    raw = tmp_path / "raw"
    raw.mkdir()
    with (tmp_path / "result.csv").open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=review.plan.FIELDS)
        writer.writeheader()
        for c in cells:
            key = c["case_id"]
            count = review.plan.expected_ops(c)
            notes = dict(err=0, bstat_ok=1, bstat_ops_done=count, bstat_p0_ar_fire=count//2,
                         bstat_p1_ar_fire=count//2, bstat_p0="engaged", hugetlb=1, node=int(c["path"] == "P1"),
                         target_hdm=0, d2h_bypass=0, src_placed_frac=1, src_placed=c["window_bytes"],
                         imc_bracket="per_pass", imc_passes=50, hw_s=.1,
                         host_flush_post="ok" if c["op"] == "rd_shared" else "skipped",
                         rep_wall_s=1)
            row = dict(completed_ops=count, issued_ops=count,
                       notes=";".join(f"{k}={v}" for k, v in notes.items()))
            (raw / (key + ".json")).write_text(json.dumps(dict(cell=c, rc=0, ready=True, argv=["private-host"])))
            with (raw / (key + ".csv")).open("w", newline="") as fp:
                w = csv.DictWriter(fp, fieldnames=list(row))
                w.writeheader()
                w.writerow(row)
            writer.writerow(review.driver.reduce_cell(c, row, 0, True, "", "", ""))
    copy = tmp_path / "public"
    assert review.check_run(tmp_path, copy)["cells"] == 24
    assert review.check_run(copy) == review.check_run(tmp_path)
    assert all("private-host" not in f.read_text() for f in copy.rglob("*") if f.is_file())
    path.write_text(json.dumps(dict(manifest, bmc_unchanged=False)))
    with pytest.raises(ValueError, match="Restoration"):
        review.check_run(tmp_path)
    path.write_text(json.dumps(manifest))
    target = raw / (key + ".csv")
    target.write_text(target.read_text().replace("err=0", "err=1"))
    with pytest.raises(ValueError, match="disagree"):
        review.check_run(tmp_path)
