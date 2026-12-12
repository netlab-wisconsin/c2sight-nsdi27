#!/usr/bin/env python3
"""Freeze the E6 WRITE series for the Path 1 / Path 3 saturation figure.

Figure work order 2026-09-02 F3 item 3.  Source: the wr_saturation campaign
(`log/wr_saturation/v1_20260902`, ds doc/specs/2026-09-02-wr-saturation-ds.zh.md,
results doc/opened_issues/wr_saturation/README.md).

Two products, mirroring the read side's two:
  data/host_curves_wr.csv    16 socket-1 cores WRITING lines held M in 16 other
                             cores -- the write twin of host_curves.csv, same
                             holder placement, same thread axis.
  data/device_marks_wr.csv   the device writing those same lines, all THREE
                             D2H write opcodes: ItoMWr (`nc_push`), WOWrInvF
                             (`nc`) and RdOwnNoData (`owned`), both placements.

TWO RUNS, ONE CSV (rev 2, 2026-09-03).  ItoMWr and WOWrInvF are the rev 1
campaign, v1_20260902; RdOwnNoData is rev 2, v2_owned_20260903_0226 (design
spec §10), a separate batch so no rev 1 cell was re-run.  Both are read here
and both are recorded in the provenance; the host curve comes from rev 1 only,
which its `batch == "host_corem"` filter already guarantees.

UNITS.  bw_run reports GiB/s of bytes STORED; this writes GB/s (x 1.073741824)
to match the read CSVs' `gbs_median`, and keeps the "stored" qualifier in the
column name so nobody reads it as bus traffic -- an ordinary RFO store moves
about twice its stored bytes across the bus.

GATE.  Only rows the reducer marked G_FWD:ok are frozen for the host curve;
the far row's 1/2/4/8-thread cells fail that gate because the far home issues
a speculative memory read at low concurrency (results doc section 2), so they
are written with gate=SPEC_READ and the plot script decides what to do with
them rather than this script dropping them.
"""
import csv, datetime, hashlib, json, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
RUN = os.path.join(REPO, "log", "wr_saturation", "v1_20260902")
SUM = os.path.join(RUN, "analysis", "summary.csv")
# rev 2 (ds §10): the third device write opcode, its own campaign.
RUN2 = os.path.join(REPO, "log", "wr_saturation", "v2_owned_20260903_0226")
SUM2 = os.path.join(RUN2, "analysis", "summary.csv")
DATA = os.path.join(HERE, "data")
GIB = 1.073741824

SERIES = {"IntraC": "IntraC", "InterC": "InterC"}       # host, holder socket
DEV = {("IntraD", "split/nc_push"): ("InterD", "ItoMWr", "split"),
       ("InterD", "split/nc_push"): ("InterC/D", "ItoMWr", "split"),
       ("IntraD", "split/nc"): ("InterD", "WOWrInvF", "split"),
       ("InterD", "split/nc"): ("InterC/D", "WOWrInvF", "split"),
       ("IntraD", "shard/nc_push"): ("InterD", "ItoMWr", "shard"),
       ("InterD", "shard/nc_push"): ("InterC/D", "ItoMWr", "shard"),
       ("IntraD", "shard/nc"): ("InterD", "WOWrInvF", "shard"),
       ("InterD", "shard/nc"): ("InterC/D", "WOWrInvF", "shard"),
       # rev 2: the allocating write.  Same two placements, same two series.
       ("IntraD", "split/owned"): ("InterD", "RdOwnNoData", "split"),
       ("InterD", "split/owned"): ("InterC/D", "RdOwnNoData", "split"),
       ("IntraD", "shard/owned"): ("InterD", "RdOwnNoData", "shard"),
       ("InterD", "shard/owned"): ("InterC/D", "RdOwnNoData", "shard")}


def sha(p):
    h = hashlib.sha256()
    for b in iter(lambda: open(p, "rb").read(), b""):
        h.update(b); break
    return hashlib.sha256(open(p, "rb").read()).hexdigest()


def main():
    rows = list(csv.DictReader(open(SUM, newline=""))) \
         + list(csv.DictReader(open(SUM2, newline="")))
    os.makedirs(DATA, exist_ok=True)

    host = []
    for r in rows:
        if r["row"] != "host_corem" or r["batch"] != "host_corem":
            continue
        gate = "PASS" if "G_FWD:ok" in r["gate"] else "SPEC_READ"
        host.append(dict(series=SERIES[r["series"]], threads=int(r["x"]),
                         placement="split",
                         gbs_stored_median=round(float(r["gibs"]) * GIB, 3),
                         mops_median=round(float(r["mops"]), 3),
                         cas_rd_per_op=r["cas_rd_op"], cas_wr_per_op=r["cas_wr_op"],
                         reps=r["reps"], duty=r["duty"], gate=gate))
    host.sort(key=lambda d: (d["series"], d["threads"]))
    with open(os.path.join(DATA, "host_curves_wr.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, list(host[0])); w.writeheader(); w.writerows(host)

    dev = []
    for r in rows:
        if r["row"] != "dev_corem":
            continue
        key = (r["series"], r["variant"])
        if key not in DEV:
            continue
        name, opcode, place = DEV[key]
        dev.append(dict(series=name, opcode=opcode, placement=place,
                        rate_cap_mops=r["x"],
                        mops_median=round(float(r["mops"]), 3),
                        gbs_median=round(float(r["mops"]) * 64.0 / 1e3, 3),
                        gbs_stored_wall=round(float(r["gibs"]) * GIB, 3),
                        duty=r["duty"], cas_wr_per_op=r["cas_wr_op"],
                        reps=r["reps"]))
    dev.sort(key=lambda d: (d["opcode"], d["placement"], d["series"]))
    with open(os.path.join(DATA, "device_marks_wr.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, list(dev[0])); w.writeheader(); w.writerows(dev)

    prov = {
        "generated_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "script": os.path.relpath(os.path.abspath(__file__), REPO),
        "source_run": [os.path.relpath(RUN, REPO), os.path.relpath(RUN2, REPO)],
        "source_file": [os.path.relpath(SUM, REPO), os.path.relpath(SUM2, REPO)],
        "source_sha256": [sha(SUM), sha(SUM2)],
        "source_split": "v1_20260902 has the host curve and the ItoMWr / "
                        "WOWrInvF device marks; v2_owned_20260903_0226 has "
                        "the RdOwnNoData ones (ds rev 2 §10).  No rev 1 cell "
                        "was re-run.",
        "ds": "doc/specs/2026-09-02-wr-saturation-ds.zh.md",
        "results": "doc/opened_issues/wr_saturation/README.md",
        "units": "gbs_* are GB/s of bytes STORED (GiB/s x 1.073741824); an "
                 "ordinary RFO store moves about twice that across the bus. "
                 "The device gbs_median is mops x 64 B (the timed pass); "
                 "gbs_stored_wall is metered over the wall clock and is "
                 "duty-diluted on the shard rows (duty 0.62).",
        "prefetch": "off for the whole campaign; msr_1a4_before_run 0x20",
    }
    try:
        prov["git_sha"] = subprocess.run(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
            capture_output=True, text=True).stdout.strip()
    except Exception:
        pass
    with open(os.path.join(DATA, "provenance_write.json"), "w") as fh:
        json.dump(prov, fh, indent=2)
    print("wrote data/host_curves_wr.csv (%d rows), data/device_marks_wr.csv "
          "(%d rows), data/provenance_write.json" % (len(host), len(dev)))


if __name__ == "__main__":
    sys.exit(main())
