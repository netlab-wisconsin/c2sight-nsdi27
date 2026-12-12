"""Reconstruct one WrInv event chain; check it against independent PMON.

Offline only. Budgets are reused assumptions, not fitted stage measurements.
Run the raw-data audit in validation_report before regenerating this record.
"""
import csv
import hashlib
import json
from pathlib import Path
from statistics import mean

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4]
AUDIT = ROOT / "log/partial_write_paths/20260912_path1_ncp_audit"


def read_csv(path):
    with path.open() as f:
        return list(csv.DictReader(f))


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build():
    validation = json.loads((AUDIT / "validation.json").read_text())
    # Verify the raw audit's input provenance before reusing its reductions.
    for name, expected in validation["inputs_sha256"].items():
        assert digest(ROOT / name) == expected, f"audit input changed: {name}"
    observations = read_csv(HERE / "data/observations.csv")
    timing = read_csv(AUDIT / "h63_timing.csv")
    counters = read_csv(AUDIT / "h63_counters.csv")
    partial = [r for r in observations if r["label"] == "P1"
               and r["hint"] == "nc_push" and r["mask"] != "full64"]
    measured = float(next(r for r in partial if r["mask"] == "lo63")["measured_ns"])
    prq_reps = [float(r["prq_mean_ns"]) for r in timing
                if r["path"] == "1" and r["label"] == "NCP"]
    assert len(prq_reps) == 3

    # Keep distinct semantic keys for partial preparation and GO retirement:
    # neither is the historical full-line post-send push/ExtCmp event.
    events = [
        ("hmc_miss", 200, "HMC lookup and miss", "common device head"),
        ("link", 45, "D2H WrInv request", "CXL.cache WrInv"),
        ("tor", 22, "CHA PRQ allocation and pipeline", "one PRQ insert/op; LDir strip overlaps"),
        ("snp", 38, "Local SnpInv and dirty-holder response", "SF_E=1 and constructed M holder; no OSB"),
        ("comp", 30, "Route dirty data to the home write path", "hypothesized routing budget"),
        ("dirty_wb", 30, "Write back old dirty line toward memory", "one of two HA writes; serial placement assumed"),
        ("link", 45, "H2D WritePull", "after old-data handling in this candidate; order not measured"),
        ("partial_prep", 60, "Device prepares and dispatches byte-enabled data", "hypothesized serial budget; not calibrated by full-line push tail"),
        ("link", 45, "D2H byte-enabled data", "64B transfer with 63 valid bytes"),
        ("rmw_rd", 67, "Memory-side RMW read to preserve the masked byte", "iMC read distribution; no extra CHA/GDir read; duration uncalibrated"),
        ("partial_wr", 30, "Write merged result toward memory", "second HA write; about two iMC CAS writes in total"),
        ("comp", 30, "Form and route final GO after memory completion", "WrInv completion semantics; routing duration assumed"),
        ("link", 45, "H2D GO", "separate from WritePull for WrInv"),
        ("go_retire", 30, "Device retires GO and completes the write", "generic completion budget; not ExtCmp"),
    ]
    canon = {}
    for r in read_csv(ROOT / "doc/writing/plots/breakdown/hypothesis_segments.csv"):
        canon.setdefault(r["bucket"], set()).add(float(r["ns"]))
    aliases = {"dirty_wb": "mem_wr", "partial_wr": "mem_wr", "rmw_rd": "gdir",
               "partial_prep": "push", "go_retire": "extcmp"}
    for key, ns, _, _ in events:
        if key == "hmc_miss":
            assert ns == sum(canon["hmc_rd"]) + sum(canon["hmc_miss"])
        else:
            assert ns in canon[aliases.get(key, key)], (key, ns)
    stages, t = [], 0
    for key, ns, event, evidence in events:
        stages.append(dict(seq=len(stages)+1, bucket=key, ns=ns,
                           start_ns=t, end_ns=t+ns, event=event, evidence=evidence))
        t += ns
    start = stages[2]["start_ns"] + stages[2]["ns"] / 2
    end = stages[11]["end_ns"]
    prq_model = end - start

    # These fixed-budget ablations test placement sensitivity, not uniqueness.
    alternatives = []
    for name, hidden in [
        ("serial candidate", 0),
        ("dirty route/write overlaps WritePull-data", 60),
        ("snoop plus dirty route/write overlaps WritePull-data", 98),
        ("device 60 ns is a post-send parallel tail", 60),
        ("no separate dirty-data routing budget", 30),
    ]:
        alternatives.append(dict(name=name, model_ns=t-hidden,
                                 residual_ns=measured-t+hidden,
                                 prq_model_ns=prq_model-hidden,
                                 prq_observed_minus_model_ns=mean(prq_reps)-prq_model+hidden))

    count_checks = []
    expected = {"tor_ins_prq": 1, "sf_e": 1, "llc_wr_local": 0,
                "req_wr_local": 2, "req_rd_local": 0, "osb_bcst": 0,
                "dir_lookup_snp": 0, "dir_lookup_nosnp": 0,
                "prq0_rej": 0, "prq1_rej": 0}
    for key, value in expected.items():
        reps = [r for r in counters if r["path"] == "1" and r["label"] == "NCP"
                and r["socket"] == "1" and r["figure"] == key]
        assert len(reps) == 3
        ok = all(float(r["ci95_lo"]) > value-.5
                 and float(r["ci95_hi"]) < value+.5 for r in reps)
        assert ok, key
        count_checks.append(dict(counter=key, expected_per_op=value, pass_all_reps=ok,
                                 means=[float(r["mean"]) for r in reps]))
    imc = {key: [float(r["median"]) for r in counters
                 if r["path"] == "1" and r["label"] == "NCP"
                 and r["socket"] == "1" and r["figure"] == key]
           for key in ("imc_cas_rd", "imc_cas_wr", "m2m_rd")}
    sources = [HERE / "data/observations.csv", AUDIT / "h63_timing.csv",
               AUDIT / "h63_counters.csv", AUDIT / "validation.json",
               ROOT / "doc/writing/plots/breakdown/hypothesis_segments.csv",
               Path(__file__).resolve()]
    return dict(
        date="2026-09-12", kind="event reconstruction; serial scheduling hypothesis",
        path=1, opcode="WrInv", measured_ns=measured, model_ns=t,
        residual_ns=measured-t, steps=[[e[0], e[1]] for e in events], stages=stages,
        prq_mean_ns=mean(prq_reps), prq_rep_means_ns=prq_reps,
        prq_scope="Sep 11 H63; lo63; fenced; independent of plain task latency",
        prq_model_ns=prq_model,
        prq_model_anchor="midpoint of first TORPipe to final GO dispatch; schematic convention, not measured boundaries",
        prq_model_start_ns=start, prq_model_end_ns=end,
        alternatives=alternatives, cha_count_checks=count_checks,
        memory_window_medians=imc,
        mask_checks=[dict(mask=r["mask"], measured_ns=float(r["measured_ns"]),
                          model_ns=t, residual_ns=float(r["measured_ns"])-t) for r in partial],
        limitations=[
            "The 23 ns residual stays unexplained; it is not a priced event.",
            "PMON constrains event counts, not payload identities or event ordering.",
            "Serial old-data handling before WritePull and 60 ns data preparation are hypotheses.",
            "The full-line 60 ns post-send tail does not establish a partial preparation delay.",
            "67 ns reuses a memory-service scale; iMC RMW duration is not independently calibrated.",
            "iMC/M2M medians have heavy-tailed distributions; no integer mean/CI claim.",
            "PRQ agreement is conditional on the anchor and retirement assumptions; other schedules with waits remain possible.",
            "This is a retrospective P1 reconstruction, not a validated universal four-path model.",
        ],
        validation_report="log/partial_write_paths/20260912_path1_ncp_audit/event_reconstruction.zh.md",
        source_hashes={str(p.relative_to(ROOT)): digest(p) for p in sources},
    )


if __name__ == "__main__":
    row = build()
    (HERE / "data/path1_ncp_revision.json").write_text(json.dumps(row, indent=2)+"\n")
    print(f"event sum {row['model_ns']} ns; measured {row['measured_ns']} ns; "
          f"residual {row['residual_ns']:+g} ns; "
          f"PRQ model {row['prq_model_ns']:g} / measured {row['prq_mean_ns']:.3f} ns")
