"""Maintainer projection. Run from the repository root with an output directory."""
import csv
import hashlib
import json
from pathlib import Path
import sys

from tor import GROUPS, RUNS, HOST, read

TOR_FIELDS = """opcode path corner rep class_req socket_req cha_index bucket_n
occ_req ins_req uncore_ghz gate_ins_req gate_clock gate_cha gate_reject
gate_latency instrument_ok_req quotable_req e2e_median_ns""".split()
HOST_FIELDS = """victim_socket victim_node cha_group press_threads_active rep
valid solo_l3_miss_per_hop achieved_total_gib_s""".split()


def project(target):
    target.mkdir(parents=True, exist_ok=True)
    sources = {}
    refs = json.loads(HOST.with_name("provenance_selfload.json").read_text())

    def capture(directory):
        manifest = directory / "manifest.json"
        result = directory / "result.csv"
        meta = json.loads(manifest.read_text())
        digest = hashlib.sha256(result.read_bytes()).hexdigest()
        if directory.parent.name == "host_bw_lat":
            if refs["sources"][str(result)] != digest or meta["git_sha"] != refs["git_sha"]:
                raise ValueError(result)
        elif meta["run_id"] != directory.name or meta["args"]["pmon_idle"] != "matched":
            raise ValueError(manifest)
        sources[str(directory)] = dict(git_sha=meta["git_sha"], result_sha256=digest,
                                       manifest_sha256=hashlib.sha256(manifest.read_bytes()).hexdigest())
        return read(result)

    def save(name, fields, rows):
        with (target / name).open("x", newline="") as stream:
            writer = csv.DictWriter(stream, fields, extrasaction="ignore", lineterminator="\n")
            writer.writeheader()
            writer.writerows(rows)

    residency = []
    for op, run in RUNS.items():
        residency.extend(r for r in capture(Path(run)) if r["opcode"] == op and r["path"] != "0")
    host = []
    for node, groups in GROUPS.items():
        for group in groups:
            directory = Path(f"log/host_bw_lat/selfload_rd_s{node}mem_20260904_rev2_{group}")
            for r in capture(directory):
                if (r["run_id"], r["victim_node"], r["cha_group"], r["pressure_dir"],
                    r["probe_op"], r["ladder_mode"]) != (directory.name, node, group, "rd", "rd", "threads"):
                    raise ValueError(directory)
                if r["press_threads_active"] != "0":
                    host.append(r)
    save("tor_reads.csv", TOR_FIELDS, residency)
    save("tor_host.csv", HOST_FIELDS, host)
    with (target / "tor_sources.json").open("x") as stream:
        print(json.dumps(sources, indent=2), file=stream)


if __name__ == "__main__":
    project(Path(sys.argv[1]))
