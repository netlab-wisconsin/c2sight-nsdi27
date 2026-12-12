#!/usr/bin/env python3
"""Build the two frozen `tl_sim` input profiles from the breakdown data.

Design spec  : doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md sections 3.6, 3.9, 7.3
Execution sheet: doc/specs/2026-09-08-track-less-trace-sim-plan.zh.md Task 9

The script writes NO number out of its own head.  Every `latency_value` comes
from one of six sources, and the three that name a SEGMENT CSV are CHECKED
against it, so a segment renamed or re-valued upstream fails the build instead
of silently drifting.  `Author`, `Assumed` and `Unknown` cannot be checked --
there is nothing to check them against -- which is why `Author` is the weakest
provenance in the profile even though it emits `evidence=derived`:

  Seg(bucket, ns)     the value must appear under that bucket in
                      src/experiments/track_less_trace_sim/profiles/inputs/v1_segments.csv
  P1(bucket, ns)      the same, in breakdown/path13/data/path1_segments.csv
  SegSum(parts, note) two buckets of hypothesis_segments.csv added; both checked
  Author(ns, quote)   the author settled it in conversation; evidence `derived`,
                      source_path = the execution sheet, source_key =
                      author_<date>_<D#>.  NOT CHECKED: nothing in the named
                      file carries the number, so an edit here passes the build
  Assumed(ns, note)   a modelling assumption with no measurement behind it
  Unknown(note)       no value at all -- TL_LAT_UNKNOWN in the simulator

Two profiles come out, identical except for the two device-side rows:

  v1_ideal   dev_lookup = dev_install = 0   (ds section 3.5's ideal device; the main matrix)
  v1_dcoh    dev_lookup = 200, dev_install = 125   (this DCOH, for the Task 15 anchors)

Usage:
    python3 python/experiments/track_less_trace_sim/build_profile.py \
        --out src/experiments/track_less_trace_sim/profiles --n-cha 32 --n-imc 8
"""

import argparse
import csv
import datetime
import glob
import hashlib
import json
import pathlib
import sys

REPO = pathlib.Path(__file__).resolve().parents[3]
MODEL_NOTES = "doc/trace_model.md"
# The v1 simulator used a 20 ns ExtCmp estimate. Freeze the segment table
# at the revision that checked in v1 (b5534180). Later paper tables use 30 ns.
SEG = "src/experiments/track_less_trace_sim/profiles/inputs/v1_segments.csv"
P1SEG = "src/experiments/track_less_trace_sim/profiles/inputs/path1_segments.csv"
PROV = "src/experiments/track_less_trace_sim/profiles/inputs/hypothesis_provenance.json"
PROV_TOR = "src/experiments/track_less_trace_sim/profiles/inputs/provenance_tor.json"
TOR24 = "src/experiments/track_less_trace_sim/profiles/inputs/tor_residency.csv"



COLS = ("module_id,socket,instance,queue_group,service_kind,operation,latency_value,latency_unit,"
        "source_clock_hz,enqueue_interval_cycles,dequeue_interval_cycles,evidence,source_path,source_key,"
        "notes").split(",")

# The clock label on the TOR anchors disagrees with the author's 2.4 GHz (D5).
# The ns values are imported as PHYSICAL time and are never rescaled; the
# conflict is recorded so a reader can see it was noticed, not missed.
ANCHOR_CLOCK_HZ = 2300000000
ANCHOR_CONFLICT = ("author states 2.4 GHz (ds s1.2 item 9); values imported as physical ns, "
                   "not rescaled")


# --------------------------------------------------------------------------- sources

def _seg_index(path):
    """bucket -> set of the `ns` strings that appear under it."""
    idx = {}
    with open(REPO / path, newline="") as f:
        for row in csv.DictReader(f):
            idx.setdefault(row["bucket"], set()).add(row["ns"])
    return idx


class Source:
    """A latency with its provenance.  `check` runs at build time."""

    def __init__(self, ns, evidence, source_path, source_key, note):
        self.ns = ns
        self.evidence = evidence
        self.source_path = source_path
        self.source_key = source_key
        self.note = note

    def check(self, seg, p1):        # noqa: ARG002 - overridden where it matters
        return


class Seg(Source):
    def __init__(self, bucket, ns, note=""):
        super().__init__(ns, "derived", SEG, "bucket=%s" % bucket, note)
        self.bucket = bucket

    def check(self, seg, p1):
        have = seg.get(self.bucket, set())
        if str(self.ns) not in have:
            sys.exit("build_profile: %s bucket '%s' has no ns=%s (has %s) -- the segment moved, "
                     "fix the row or the source" % (SEG, self.bucket, self.ns, sorted(have)))


class P1(Source):
    def __init__(self, bucket, ns, note=""):
        super().__init__(ns, "derived", P1SEG, "bucket=%s" % bucket, note)
        self.bucket = bucket

    def check(self, seg, p1):
        have = p1.get(self.bucket, set())
        if str(self.ns) not in have:
            sys.exit("build_profile: %s bucket '%s' has no ns=%s (has %s)"
                     % (P1SEG, self.bucket, self.ns, sorted(have)))


class SegSum(Source):
    """Two buckets added: the DCOH's read + miss, which the figure draws as two
    segments of one device-side stall."""

    def __init__(self, parts, note=""):
        ns = sum(n for _, n in parts)
        super().__init__(ns, "derived", SEG,
                         "+".join("bucket=%s" % b for b, _ in parts), note)
        self.parts = parts

    def check(self, seg, p1):
        for b, n in self.parts:
            if str(n) not in seg.get(b, set()):
                sys.exit("build_profile: %s bucket '%s' has no ns=%s" % (SEG, b, n))


class Author(Source):
    def __init__(self, ns, key, quote):
        super().__init__(ns, "derived", MODEL_NOTES, key, quote)


class Assumed(Source):
    def __init__(self, ns, note):
        super().__init__(ns, "assumed", "", "", note)


class Unknown(Source):
    def __init__(self, note):
        super().__init__(None, "unknown", "", "", note)


AUTHOR_LOOKUP = Author(
    22, "author_2026-09-08_D9",
    "2026-09-08: llc/hitme/sf/rsf lookups are all 22 ns; parallel with the TOR allocation")

# --------------------------------------------------------------------------- the rows
# (module_id, socket, instance, queue_group, service_kind, operation, source)
# `socket` is LS / RS / both; `queue_group` must be empty on a delay_only row
# and non-empty on a queued one (the C loader refuses the other way round).

def rows_for(profile):
    dev_lookup = (Assumed(0, "ds s3.5 device_hit_extra_cycles=0: the ideal device")
                  if profile == "v1_ideal" else
                  SegSum([("hmc_rd", 120), ("hmc_miss", 80)], "this DCOH's lookup + miss"))
    dev_install = (Assumed(0, "ds s3.5 device_install_extra_cycles=0: the ideal device")
                   if profile == "v1_ideal" else
                   Seg("hmc_fill", 125, "this DCOH's fill"))
    R = []
    R.append(("dev_lookup", "LS", "dev", "", "delay_only", "lookup", dev_lookup))
    R.append(("dev_install", "LS", "dev", "", "delay_only", "install", dev_install))
    R.append(("cxl_d2h", "LS", "link", "", "delay_only", "cross",
              Seg("link", 45, "one CXL crossing; device to host")))
    R.append(("cxl_h2d", "LS", "link", "", "delay_only", "cross",
              Seg("link", 45, "one CXL crossing; host to device")))
    # Three ingress classes, three FIFOs (ds s3.6 "socket x CHA x ingress class"),
    # same service latency.  PRQ = the device's D2H, RRQ = a far home's inbound,
    # IPQ = an inbound snoop (host_device_queueing_effect).
    for op, grp in (("prq", "ingress_prq"), ("rrq", "ingress_rrq"), ("ipq", "ingress_ipq")):
        R.append(("host_ingress", "both", "cha*", grp, "queued", op,
                  Seg("tor", 22, "the TOR pipe; one class per ingress queue")))
    R.append(("sf_service", "both", "cha*", "sf", "queued", "lookup",
              P1("uncore", 22, "the LDir lookup strip of the path-1 breakdown")))
    for op in ("insert", "update", "remove"):
        R.append(("sf_service", "both", "cha*", "sf", "queued", op,
                  Assumed(22, "= the SF lookup; no per-operation measurement exists")))
    R.append(("llc_service", "both", "cha*", "llc", "queued", "lookup", AUTHOR_LOOKUP))
    R.append(("llc_service", "both", "cha*", "llc", "queued", "deposit",
              Assumed(22, "= the LLC lookup")))
    R.append(("rsf_service", "RS", "cha*", "rsf", "queued", "lookup", AUTHOR_LOOKUP))
    for op in ("insert", "remove"):
        R.append(("rsf_service", "RS", "cha*", "rsf", "queued", op,
                  Assumed(22, "= the RSF lookup; the path13 rdir strip is 38; the author's 22 wins for v1")))
    R.append(("hitme_service", "both", "cha*", "hitme", "queued", "lookup", AUTHOR_LOOKUP))
    for op in ("lookup", "update"):
        R.append(("dir_service", "both", "cha*", "dir", "queued", op,
                  Assumed(0, "D6: a CHA pipe stage; the 67 / 30 are booked on imc_read / imc_write")))
    R.append(("imc_read", "both", "imc*", "imc_rd", "queued", "read",
              Seg("gdir", 67, "one DRAM read; directory bits included")))
    R.append(("imc_write", "both", "imc*", "imc_wr", "queued", "write",
              Seg("mem_wr", 30, "= gdir_upd 30 (author 2026-09-06); one iMC write carries both")))
    R.append(("upi_ls2rs", "both", "upi", "", "delay_only", "cross", Seg("upi", 32)))
    R.append(("upi_rs2ls", "both", "upi", "", "delay_only", "cross", Seg("upi", 32)))
    R.append(("response_service", "both", "cha*", "resp", "queued", "comp",
              Seg("comp", 30, "the completion / GO service point")))
    R.append(("data_fwd", "both", "cha*", "", "delay_only", "fwd", Seg("data_fwd", 15)))
    R.append(("extcmp", "LS", "dev", "", "delay_only", "extcmp", Seg("extcmp", 20)))
    R.append(("dev_push", "LS", "dev", "", "delay_only", "push", Seg("push", 56)))
    return R


# --------------------------------------------------------------------------- host_profile.kv

def host_kv(n_cha, n_imc, n_cha_src, n_imc_src):
    """Every key ds s3.2.1 / s7.3 requires.  Identical in both profiles."""
    sources = ";".join([
        "n_cha=%s" % n_cha_src,
        "n_imc=%s" % n_imc_src,
        "sf_geometry=ds s3.2.1 first-version simplification, NOT the verified SPR SF",
        "llc_geometry=assumed, Intel public 1.875 MiB per slice",
        "evict_dst=%s" % MODEL_NOTES,
        "predictor=ds s3.4",
        "page_map=ds s3.2 assumed (guest VA is not a PA)",
    ])
    return [
        ("schema_version", "1"),
        ("profile_id", "PROFILE_ID"),          # replaced per profile
        # topology
        ("n_cha_ls", str(n_cha)), ("n_cha_rs", str(n_cha)),
        ("n_imc_ls", str(n_imc)), ("n_imc_rs", str(n_imc)),
        # mapping
        ("page_map", "hash"), ("page_bytes", "4096"), ("page_seed", "1"), ("pa_bits", "36"),
        ("cha_map", "hashmod"), ("cha_seed", "1"),
        ("sf_set_map", "mod"), ("imc_map", "mod_interleave"), ("imc_interleave_bytes", "256"),
        # SF: a simplification, not a measured geometry
        ("sf_sets", "2048"), ("sf_ways", "24"),
        ("sf_replacement", "lru"), ("sf_seed", "1"),
        ("sf_capacity_mode", "finite"),
        # LLC: metadata only
        ("llc_sets", "2048"), ("llc_ways", "15"), ("llc_replacement", "lru"),
        # TOR + transport
        ("tor_capacity_mode", "unbounded"), ("transport_mode", "delay_only"),
        # ds s7.3: a TOR total without the sharing relation is not enough
        ("tor_pools", "PRQ,RRQ,IPQ=separate_per_socket_per_cha"),
        # directory (D8, revised 2026-09-08 by tl_smoke block C: 2 = a far home's
        # in-memory directory is written by an OWNED / WR-OWNED device fill, never by
        # a shared one nor by any near-home fill; 0 = never, 1 = every fill)
        ("dir_update_on_device_fill", "2"), ("dir_clear_on_clean_evict", "0"),
        # where an evicted / recalled device line lands (device_evict_destination.md)
        ("evict_dst_dirty_near", "llc"), ("evict_dst_clean_near", "llc"),
        ("evict_dst_dirty_far", "dram"), ("evict_dst_clean_far", "llc"),
        ("recall_dirty_dst", "llc"),
        # device cache
        ("device_ways", "4"), ("device_replacement", "lru"),
        # predictor (ds s3.4)
        ("predictor_entries", "1024"), ("promotion_threshold", "2"), ("counter_max", "3"),
        ("predictor_seed", "1"),
        ("predictor_epoch_cycles", "65536"), ("predictor_epoch_clock", "uncore"),
        ("sources", sources),
    ]


# --------------------------------------------------------------------------- anchors

FLOW_HINT = {
    ("RdShared", "S1"): "rdshared_near", ("RdShared", "S0"): "rdshared_far",
    ("RdOwn", "S1"): "rdown_near", ("RdOwn", "S0"): "rdown_far",
    ("RdOwnNoData", "S1"): "rdownnodata_near", ("RdOwnNoData", "S0"): "rdownnodata_far",
    ("WOWrInvF", "S1"): "wowrinvf_near", ("WOWrInvF", "S0"): "wowrinvf_far",
    ("ItoMWr", "S1"): "itomwr_near", ("ItoMWr", "S0"): "itomwr_far",
}


def anchors():
    out = []
    with open(REPO / TOR24, newline="") as f:
        for r in csv.DictReader(f):
            if r["path"] not in ("2", "4") or r["quotable_req"] != "1":
                continue
            out.append({
                "kind": "tor_residency",
                "flow_hint": FLOW_HINT.get((r["opcode"], r["home"]), ""),
                "corner": r["corner"],
                "path": int(r["path"]),
                "requester": r["requester"],
                "opcode": r["opcode"],
                "home": r["home"],
                "R_req_ns": float(r["R_req_ns"]) if r["R_req_ns"] else None,
                "R_home_ns": float(r["R_home_ns"]) if r["R_home_ns"] else None,
                "quotable_home": int(r["quotable_home"]),
                "e2e_ns": float(r["e2e_ns"]) if r["e2e_ns"] else None,
                "source_path": TOR24,
                "source_clock_hz": ANCHOR_CLOCK_HZ,
                "conflict": ANCHOR_CONFLICT,
            })
    return out


# --------------------------------------------------------------------------- emit

def sha256(path):
    return hashlib.sha256((REPO / path).read_bytes()).hexdigest()


def write_profile(out_dir, profile, n_cha, n_imc, n_cha_src, n_imc_src, argv, seg, p1, stamp):
    d = pathlib.Path(out_dir) / profile
    d.mkdir(parents=True, exist_ok=True)

    lines = [",".join(COLS)]
    src_rows = []
    for mod, sock, inst, grp, kind, op, s in rows_for(profile):
        s.check(seg, p1)
        val = "" if s.ns is None else ("%g" % s.ns)
        enq = "1" if kind == "queued" else ""
        deq = "1" if kind == "queued" else ""
        rec = [mod, sock, inst, grp, kind, op, val, "ns", "", enq, deq,
               s.evidence, s.source_path, s.source_key, s.note]
        for i, v in enumerate(rec):
            if "," in v or '"' in v:
                sys.exit("build_profile: field %s of %s/%s contains a comma or quote: %r"
                         % (COLS[i], mod, op, v))
        lines.append(",".join(rec))
        src_rows.append({
            "module_id": mod, "operation": op, "socket": sock, "instance": inst,
            "queue_group": grp, "service_kind": kind,
            "latency_value": s.ns, "latency_unit": "ns", "source_clock_hz": None,
            "evidence": s.evidence, "source_path": s.source_path,
            "source_key": s.source_key, "notes": s.note,
        })
    (d / "modules.csv").write_text("\n".join(lines) + "\n")

    kv = [(k, profile if k == "profile_id" else v) for k, v in host_kv(n_cha, n_imc, n_cha_src, n_imc_src)]
    (d / "host_profile.kv").write_text(
        "# %s/host_profile.kv -- generated by python/experiments/track_less_trace_sim/build_profile.py\n"
        "# ds 2026-09-08-track-less-trace-sim sections 3.2.1 / 7.3.  Do not hand-edit: rebuild.\n" % profile
        + "".join("%s=%s\n" % (k, v) for k, v in kv))

    (d / "parameter_sources.json").write_text(json.dumps({
        "schema_version": 1,
        "profile_id": profile,
        "built_by": "python/experiments/track_less_trace_sim/build_profile.py",
        "rows": src_rows,
        "anchors": anchors(),
        "hypothesis_provenance": json.loads((REPO / PROV).read_text())["status"],
        "clock_note": {
            "model_uncore_clock_hz": 2400000000,
            "anchor_source_clock_hz": ANCHOR_CLOCK_HZ,
            "conflict": ANCHOR_CONFLICT,
            "source": PROV_TOR,
        },
    }, indent=1) + "\n")

    (d / "BUILD.txt").write_text(
        "argv: %s\n"
        "built: %s\n"
        "profile: %s\n"
        "inputs (sha256):\n%s\n"
        % (" ".join(argv), stamp, profile,
           "".join("  %s  %s\n" % (sha256(p), p) for p in (SEG, P1SEG, PROV, PROV_TOR, TOR24))))
    return d


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", required=True, help="directory to write v1_ideal/ and v1_dcoh/ into")
    ap.add_argument("--n-cha", type=int, default=None,
                    help="CHA slices per socket (default: count /sys/devices/uncore_cha_*)")
    ap.add_argument("--n-imc", type=int, default=8, help="memory controllers per socket (default 8)")
    a = ap.parse_args(argv)

    if a.n_cha is None:
        n = len(glob.glob("/sys/devices/uncore_cha_*"))
        if n == 0:
            ap.error("--n-cha is required here: /sys/devices/uncore_cha_* is empty "
                     "(no uncore PMU on this machine)")
        a.n_cha, n_cha_src = n, "len(glob /sys/devices/uncore_cha_*) on the build host"
    else:
        n_cha_src = "--n-cha on the command line"
    n_imc_src = "--n-imc on the command line (default 8; see %s)" % MODEL_NOTES

    seg, p1 = _seg_index(SEG), _seg_index(P1SEG)
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    for profile in ("v1_ideal", "v1_dcoh"):
        d = write_profile(a.out, profile, a.n_cha, a.n_imc, n_cha_src, n_imc_src,
                          ["build_profile.py"] + argv, seg, p1, stamp)
        print("wrote %s" % d)
    return 0


if __name__ == "__main__":
    sys.exit(main())
