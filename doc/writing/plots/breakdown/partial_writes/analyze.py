#!/usr/bin/env python3
"""Freeze and challenge the 63 B write hypotheses, using existing runs only.

The same-campaign full64 controls test *differences*. Legacy event budgets
test a separate, absolute reconstruction. Neither test calibrates a stage.
Run with --check to reproduce every frozen artifact without writing it.
"""
import argparse
import csv
import hashlib
import io
import json
import re
from pathlib import Path

HERE = Path(__file__).resolve().parent
BREAKDOWN = HERE.parent
REPO = HERE.parents[4]
DEFAULT_RUN = "log/partial_write_paths/20260911_013521_remeasure"
TOPOLOGIES = ("ls_ls_m", "ls_none_i", "ls_rs_m", "rs_none_i",
              "rs_rs_m", "hdm_none_i", "hdm_rs_m")
LABELS = dict(zip(TOPOLOGIES, ("P1", "P2", "P3", "P4", "RS M control", "HB I", "HB M")))
PATH = dict(zip(TOPOLOGIES[:4], range(1, 5)))
MASKS = ("lo8", "lo32", "lo63", "full64")


def read_csv(path):
    with path.open(newline="") as f:
        return list(csv.DictReader(f))


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def csv_text(rows):
    f = io.StringIO(newline="")
    writer = csv.DictWriter(f, fieldnames=list(rows[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)
    return f.getvalue()


def prq_evidence(root, attempt, inputs):
    """Validate PASS_N OCC/INS; use recorded 0x620, not net CLOCKTICKS.

    Net CLOCKTICKS is WORK-IDLE and cannot supply the frequency. PRQ OCC
    and INS are from the same pass. Ranges are over five matched replays.
    """
    manifest_path = REPO / attempt["path"] / "manifest.json"
    manifest = json.loads(manifest_path.read_text())
    def find_pin(obj):
        if isinstance(obj, dict):
            if "msr_620_run" in obj:
                return obj["msr_620_run"]
            for value in obj.values():
                found = find_pin(value)
                if found:
                    return found
    pin = find_pin(manifest)
    assert pin and all(int(v, 16) == 0x1717 for v in pin.values()), pin
    inputs.add(manifest_path)
    summary_path = REPO / attempt["path"] / "pmon.csv"
    summary = {r["case_id"]: r for r in read_csv(summary_path)}
    inputs.add(summary_path)
    out = []
    for r in read_csv(REPO / attempt["path"] / "result.csv"):
        assert r["valid"] == "1"
        report_path = root / r["source_raw"] / "result.rpt"
        report = report_path.read_text()
        inputs.add(report_path)
        def stats(name):
            line = next(line for line in report.splitlines()
                        if re.match(r"\s+" + name + r"\s+\d", line))
            matches = re.findall(r"([\d.]+)\[([\d.]+),([\d.]+)\]", line)
            assert len(matches) == 3, (name, line)
            return [tuple(map(float, x)) for x in matches]
        occ, ins = stats("tor_occ_prq"), stats("tor_ins_prq")
        n = int(summary[r["case_id"]]["replay_samples"])
        assert ins[1] == (n, n, n) and ins[0] == (0, 0, 0), ins
        assert occ[1][0] == float(summary[r["case_id"]]["tor_occ_prq_s1"])
        assert occ[1][1] > 0 and (occ[1][2]-occ[1][1])/n/2.3 < 30
        assert re.search(r"positive control = [1-9]\d* beats \[instrument PASS\]", report)
        assert "MEASUREMENT h2d = 0 beats over 64 measured ops" in report
        out.append(dict(topology=r["topology_id"], hint=r["hint"], mask=r["mask_id"],
                        pmon_task_p50_ns=float(r["lat_p50_ns"]), prq_ns=occ[1][0]/n/2.3,
                        prq_min_ns=occ[1][1]/n/2.3, prq_max_ns=occ[1][2]/n/2.3,
                        inserts_per_op=1.0, uncore_ghz=2.3, h2d_snoops=0,
                        scope="lo8/full64 replay; mean residency; not lo63 or per-op timestamps",
                        source=str(report_path.relative_to(REPO))))
    return out


def build(run):
    root = REPO / run
    index_file = root / "run_index.json"
    index = json.loads(index_file.read_text())
    selected = {}
    inputs = {index_file}
    for phase in ("lat", "bw", "pmon", "timer"):
        attempts = [a for a in index["phases"][phase] if a["status"] == "complete"]
        selected[phase] = attempts[-1]
        for stem in ("result", "summary", "manifest"):
            suffix = ".json" if stem == "manifest" else ".csv"
            source = REPO / selected[phase]["path"] / (stem + suffix)
            assert digest(source) == selected[phase][stem + "_sha256"], source
            inputs.add(source)

    # Recompute the campaign-level latency table from the selected phase,
    # rather than trusting an analysis file left by a different attempt.
    import sys
    sys.path.insert(0, str(REPO / "python/experiments/partial_write_paths"))
    from analyze_partial_write import latency_summary
    lat = latency_summary(read_csv(REPO / selected["lat"]["path"] / "result.csv"), run)
    key = lambda r: (r["topology_id"], r["hint"], r["mask_id"], r["timing_mode"])
    stored_path = root / "analysis/latency_summary.csv"
    stored = {key(r): r for r in read_csv(stored_path)}
    inputs.add(stored_path)
    for r in lat:
        assert r["status"] == "complete" and r["valid_reps"] == 3
        assert r["timer_frame"] == ("task_cycles" if r["timing_mode"] == "plain"
                                    else "task_cycles_write_plus_barrier")
        for metric in ("lat_p50_ns_median", "lat_p50_ns_min", "lat_p50_ns_max"):
            assert float(r[metric]) == float(stored[key(r)][metric]), (key(r), metric)
    by_key = {key(r): r for r in lat}
    prq = prq_evidence(root, selected["pmon"], inputs)
    prq_index = {(r["topology"], r["hint"], r["mask"]): r for r in prq}

    observations = []
    for topo in TOPOLOGIES:
        for hint in ("nc", "nc_push"):
            for mask in MASKS:
                r = by_key[topo, hint, mask, "plain"]
                expected = "NA" if topo.startswith("hdm") else {
                    ("nc", False): "WOWrInv", ("nc", True): "WOWrInvF",
                    ("nc_push", False): "WrInv", ("nc_push", True): "ItoMWr",
                }[hint, mask == "full64"]
                assert r["op_expected"] == expected
                observations.append(dict(topology=topo, label=LABELS[topo], hint=hint,
                    mask=mask, bytes=int(r["write_bytes"]), opcode=expected,
                    measured_ns=r["lat_p50_ns_median"], min_ns=r["lat_p50_ns_min"],
                    max_ns=r["lat_p50_ns_max"], valid_reps=r["valid_reps"],
                    timer_frame=r["timer_frame"], source_raw=r["source_raw"], case_ids=r["case_ids"]))

    def value(topo, hint, mask="lo63"):
        return by_key[topo, hint, mask, "plain"]["lat_p50_ns_median"]

    # Fixed, existing budgets; do not optimize them against the new medians.
    hyp_file = BREAKDOWN / "hypothesis_segments.csv"
    hyp = read_csv(hyp_file)
    inputs.add(hyp_file)
    full_chains = {p: [(r["bucket"], float(r["ns"])) for r in hyp
                      if int(r["path"]) == p and r["bar"].endswith("WOWrInvF")
                      and r["branch"] == "crit"] for p in range(1, 5)}
    # hdm_host_bias/ moved to plots/_archive/breakdown/ on 2026-09-16.
    hb_dir = BREAKDOWN.parent / "_archive/breakdown/hdm_host_bias/data"
    hb_file = hb_dir / "event_bars.json"
    revision_file = hb_dir / "author_revision.json"
    inputs.update((hb_file, revision_file))
    hb = {r["case"]: r for r in json.loads(hb_file.read_text())}
    revision = json.loads(revision_file.read_text())
    assert revision["routing_ns"] == 30 and revision["push_ns"] == 60

    bars, segments = [], []
    for topo in TOPOLOGIES:
        if topo == "rs_rs_m":  # independent topology control, no legacy panel
            continue
        if topo in PATH:
            nc = list(full_chains[PATH[topo]])
            # Extra DRAM read + response routing, before the final update.
            # On P1 this extra work is hypothesized to be hidden, NOT absent.
            if topo != "ls_ls_m":
                at = max(i for i, (b, _) in enumerate(nc) if b == "mem_wr")
                nc[at:at] = [("gdir", 67), ("comp", 30)]
            # WrInv: separate pull, data, memory completion and final GO.
            # Dirty writeback can run during pull/data; this is a proposed
            # overlap, not a second allocation (PMON observes one PRQ/op).
            ncp = [("hmc_rd", 120), ("hmc_miss", 80), ("link", 45), ("tor", 22)]
            remote = topo in ("ls_rs_m", "rs_none_i")
            if remote:
                ncp += [("upi", 32)]
            ncp += [("link", 45), ("push", 60), ("link", 45)]
            if topo == "ls_rs_m":
                # Dirty holder's response must reach the LS home before
                # reading/merging the old bytes there.
                ncp += [("upi", 32)]
            ncp += [("gdir", 67), ("mem_wr", 30), ("comp", 30)]
            if topo == "rs_none_i":
                ncp += [("upi", 32)]
            ncp += [("link", 45), ("extcmp", 30)]
        else:
            dirty = topo == "hdm_rs_m"
            case = "HDM.S0_M.CXL_W-nc" if dirty else "HDM.S0_I.CXL_W-nc"
            nc = [(s["bucket"], s["ns"]) for s in hb[case]["steps"]]
            if dirty:
                # Existing author revision: Routing30 after dirty return.
                nc.insert(7, ("comp", 30))
            at = max(i for i, (b, _) in enumerate(nc) if b == "hdm_wr")
            nc.insert(at, ("hdm_rd", 100))
            # Host-flow candidate for a partial strongly ordered HDM write.
            # No wire opcode claim: these rows have interface-only evidence.
            ncp = [("dmc_lkup", 120), ("dmc_miss", 80), ("link", 45), ("tor", 22)]
            if dirty:
                ncp += [("upi", 32), ("snp", 38), ("upi", 32), ("comp", 30),
                        ("link", 45), ("mc_path", 60), ("hdm_wr", 120), ("link", 45)]
            ncp += [("comp", 30), ("link", 45), ("push", 60), ("link", 45),
                    ("link", 45), ("mc_path", 60), ("hdm_rd", 100), ("hdm_wr", 120),
                    ("link", 45), ("comp", 30), ("link", 45), ("extcmp", 30)]
        for hint, chain in (("nc", nc), ("nc_push", ncp)):
            observed = by_key[topo, hint, "lo63", "plain"]
            total = sum(ns for _, ns in chain)
            name = "NC" if hint == "nc" else "NCP"
            bar = dict(topology=topo, label=LABELS[topo], op=name, hint=hint,
                       measured_ns=value(topo, hint), min_ns=observed["lat_p50_ns_min"],
                       max_ns=observed["lat_p50_ns_max"], full64_ns=value(topo, hint, "full64"),
                       model_ns=total, residual_ns=value(topo, hint)-total,
                       tor_residency_ns=None,
                       prq_lo8_proxy_ns=prq_index[topo, hint, "lo8"]["prq_ns"],
                       mask="lo63", write_bytes=63,
                       timer_frame="task_cycles", status="candidate; not a calibrated partition",
                       steps=[dict(bucket=b, ns=ns) for b, ns in chain])
            bars.append(bar)
            for seq, (bucket, ns) in enumerate(chain, 1):
                segments.append(dict(topology=topo, op=name, seq=seq, bucket=bucket, ns=ns,
                                     evidence="transferred hypothesis budget; not directly timed"))

    # Challenge simple explanations against ALL seven topologies and all
    # partial masks, not only the four corners used to draw the legacy paths.
    checks = []
    for topo in TOPOLOGIES:
        local_dirty = topo in ("ls_ls_m", "rs_rs_m")
        for mask in MASKS[:-1]:
            delta = value(topo, "nc", mask)-value(topo, "nc", "full64")
            predictions = {
                "NC: no additional work": 0,
                "NC: always expose DRAM read+route": 97,
                "NC: hide read when holder shares home": 0 if local_dirty else 97,
                "NC: expose HDM read budget": 100,
                "NCP: NCPF plus one read+route": 97,
                "NCP: NC plus uniform 200": 200,
            }
            for hypothesis, prediction in predictions.items():
                if hypothesis.endswith("HDM read budget") and not topo.startswith("hdm"):
                    continue
                measured = (value(topo, "nc_push", mask)-value(topo, "nc_push", "full64")
                            if hypothesis.startswith("NCP: NCPF") else
                            value(topo, "nc_push", mask)-value(topo, "nc", mask)
                            if hypothesis.startswith("NCP: NC") else delta)
                checks.append(dict(hypothesis=hypothesis, topology=topo, mask=mask,
                                   measured_delta_ns=measured, predicted_delta_ns=prediction,
                                   error_ns=measured-prediction,
                                   within_15ns=abs(measured-prediction) <= 15))

    prq_deltas = []
    for topo in TOPOLOGIES:
        for hint in ("nc", "nc_push"):
            a, b = (prq_index[topo, hint, m] for m in ("lo8", "full64"))
            duration = a["prq_ns"]-b["prq_ns"]
            task = a["pmon_task_p50_ns"]-b["pmon_task_p50_ns"]
            prq_deltas.append(dict(topology=topo, hint=hint,
                                   task_delta_ns=task, prq_delta_ns=duration,
                                   task_minus_prq_delta_ns=task-duration,
                                   interpretation="task medians minus PRQ means; accounting constraint, not a timed stage"))

    # Same-run topology differences test the drawn scheduling assumptions.
    model = {(b["topology"], b["hint"]): b["model_ns"] for b in bars}
    contrasts = []
    for a, b in (("ls_ls_m", "ls_none_i"), ("ls_rs_m", "ls_none_i"),
                 ("rs_none_i", "ls_none_i"), ("hdm_rs_m", "hdm_none_i")):
        for hint in ("nc", "nc_push"):
            pred = model[a, hint]-model[b, hint]
            measured = value(a, hint)-value(b, hint)
            contrasts.append(dict(a=a, b=b, hint=hint, measured_delta_ns=measured,
                                  predicted_delta_ns=pred, error_ns=measured-pred,
                                  within_15ns=abs(measured-pred) <= 15))

    bw_file = root / "analysis/bw_summary.csv"
    pmon_file = root / "analysis/pmon_summary.csv"
    inputs.update((bw_file, pmon_file))
    bw_evidence = [r for r in read_csv(bw_file) if r["phase"] == "bw" and r["ports"] == "2"
                   and r["mask_id"] in ("lo63", "full64")]
    for r in bw_evidence:
        assert r["status"] == "complete" and r["valid_reps"] == "3"
    evidence = [dict(profile=r["profile_id"], hint=r["hint"], mask=r["mask_id"],
                    reads_per_op=r["imc_rd_per_op_median"], writes_per_op=r["imc_wr_per_op_median"],
                    interpretation=("pass-bracket host-memory evidence; not a latency timeline"
                                    if r["profile_id"] in ("p1", "p3", "p3_lat_control", "hb_dram_m")
                                    else "unavailable for streams; HDM host-iMC counts are ambient"),
                    source_raw=r["source_raw"]) for r in bw_evidence]
    # Preserve the noisy PMON observations with an explicit exclusion label.
    noisy = [dict(**r, duration_use="broad counters excluded; PRQ separately recovered from raw reports; lo8 is not lo63")
             for r in read_csv(pmon_file)]

    inputs.update((Path(__file__), REPO / "python/experiments/partial_write_paths/analyze_partial_write.py",
                   REPO / "src/experiments/cacheline_latency/pmon_figs.c",
                   REPO / "doc/manuals/cxl-4.0-trans_layer_spec.pdf"))

    scores = []
    for hypothesis in dict.fromkeys(r["hypothesis"] for r in checks):
        rows = [r for r in checks if r["hypothesis"] == hypothesis]
        scores.append(dict(hypothesis=hypothesis, cases=len(rows),
                           within_15ns=sum(r["within_15ns"] for r in rows),
                           max_abs_error_ns=max(abs(r["error_ns"]) for r in rows)))
    provenance = dict(run=run, selection="selected complete lat attempt; plain; lo63; 3 valid reps",
                      statistic="median of three per-op task_cycles p50s; no historical 3 ns subtraction",
                      controls="same-campaign full64; lo8/lo32 and rs_rs_m challenge the hypothesis",
                      uncertainty="rep min/max are not confidence intervals; 15 ns is a diagnostic tolerance, not a significance test",
                      pmon="PASS_N PRQ OCC/INS checked against five-rep ranges; 2.3 GHz readback; CLST zero H2D snoops; broad counters excluded",
                      limits=["PMON masks are lo8/full64, not lo63", "no partial-write TOR residency measurement",
                              "bw iMC counts establish work, not its order or issuer",
                              "8 B PRQ is a proxy beside 63 B bars, not their own residency",
                              "HB opcodes are not captured; memory service/wait remainder is unassigned",
                              "legacy full-line phase budgets are not re-fitted to this campaign"],
                      selected_attempts=selected,
                      inputs_sha256={str(p.relative_to(REPO)): digest(p) for p in sorted(inputs)},
                      hypothesis_scores=scores, absolute_model_calibrated=False)
    outputs = {"observations.csv": csv_text(observations), "segments.csv": csv_text(segments),
               "candidate_checks.csv": csv_text(checks), "topology_checks.csv": csv_text(contrasts),
               "memory_evidence.csv": csv_text(evidence), "excluded_pmon.csv": csv_text(noisy),
               "prq_evidence.csv": csv_text(prq), "prq_deltas.csv": csv_text(prq_deltas),
               "bars.json": json.dumps(bars, indent=2)+"\n",
               "provenance.json": json.dumps(provenance, indent=2)+"\n"}
    return outputs


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--run", default=DEFAULT_RUN)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()
    outputs = build(args.run)
    for name, content in outputs.items():
        path = HERE / "data" / name
        if args.check:
            assert path.read_text() == content, f"freeze drift: {path}"
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)
    print(f"{'checked' if args.check else 'wrote'} {len(outputs)} artifacts; no hardware run")


if __name__ == "__main__":
    main()
