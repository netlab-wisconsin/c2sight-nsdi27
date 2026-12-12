"""ntw_nail (ds 2026-09-05): the schema-12 block, the peer options, the
`dir` counter group, and the runner / reducer selftests.

Design spec: doc/specs/2026-09-05-ntw-nail-ds.zh.md (sections 5, 7, 8).
No hardware: source pins + the two scripts' own --selftest.
"""
import importlib.util
import os
import re
import subprocess
import sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
PROBE_C = os.path.join(REPO, "src", "experiments", "host_bw_lat", "host_bw_lat_probe.c")
PMON_C = os.path.join(REPO, "src", "bandwidth", "bw_pmon.c")
PMON_H = os.path.join(REPO, "include", "bandwidth", "bw_pmon.h")
RUNNER = os.path.join(REPO, "python", "experiments", "host_bw_lat", "run_ntw_nail.py")
REDUCER = os.path.join(REPO, "python", "experiments", "host_bw_lat", "reduce_ntw_nail.py")

# ds section 7: the schema-12 block, appended after the rsf block's sock1_s3.
PEER_TAIL = ["peer_cpu", "peer_mode", "peer_depth", "peer_lines_po",
             "peer_lines_co", "peer_secs_po", "peer_secs_co"]


def _header():
    src = open(PROBE_C).read()
    m = re.search(r'#define HBL_CSV_HEADER \\\n(.*?)\n\n', src, re.S)
    assert m, "HBL_CSV_HEADER not found"
    body = re.sub(r"/\*.*?\*/", " ", m.group(1), flags=re.S)
    return "".join(re.findall(r'"([^"]*)"', body)).split(",")


def test_schema12_block_is_appended_last():
    cols = _header()
    assert cols[-len(PEER_TAIL):] == PEER_TAIL
    assert cols[-len(PEER_TAIL) - 1] == "sock1_s3", "the rsf block must end right before it"
    assert len(cols) == len(set(cols)), "a column name is repeated"


def test_row_writes_schema_12_and_the_peer_fields():
    src = open(PROBE_C).read()
    assert "12, e->run_id, rep," in src
    assert '",%d,%s,%d,%llu,%llu,%.3f,%.3f",   /* schema 12: the peer */' in src
    assert "cfg->peer_cpu, cfg->peer_mode_s, cfg->peer_depth," in src


def test_peer_options_are_appended_and_bound_by_index():
    body = re.sub(r"/\*.*?\*/", " ", open(PROBE_C).read(), flags=re.S)
    names = re.findall(r'\{\s*"([a-z0-9-]+)",\s*PLAT_OPT_', body)
    assert names[-4:] == ["peer-touch", "peer-mode", "peer-depth", "family-m"]
    binds = dict((int(i), d) for i, d in
                 re.findall(r'opts\[(\d+)\]\.dst = &cfg\.(\w+);', body))
    assert binds[51] == "peer_cpu" and binds[52] == "peer_mode_s"
    assert binds[53] == "peer_depth" and binds[54] == "family_m"


def test_peer_runs_only_in_the_two_windows():
    """launched before press_only, parked after co_run -- so the solo passes
    stay the probe alone and delta_p50 is the peer's effect (ds section 2)."""
    src = open(PROBE_C).read()
    i_launch = src.index("peer_launch(&g_peer);")
    i_po = src.index("2b. press_only")
    i_park = src.index("if (peer_park(&g_peer) != 0)")
    i_rec = src.index("4. recovery_after")
    assert i_po < i_launch < i_park < i_rec


def test_family_clamp_waives_the_size_gate_only_when_explicit():
    src = open(PROBE_C).read()
    assert "if (fam.m < 17 && cfg.family_m == 0) {" in src
    assert "if (fam.m < 17 && cfg.family_m > 0)" in src
    assert "fam.m = cfg.family_m;" in src


def test_dir_group_and_snoop_group_are_reachable():
    h = open(PMON_H).read()
    c = open(PMON_C).read()
    p = open(PROBE_C).read()
    # The dir group's id is this experiment's contract.  NGROUPS is not: it is
    # pinned by the NEWEST group's test (tests/unit/bw_pmon_group_test.c,
    # append-only), and later groups (llc_counter_smoke 117-128) move it.
    assert "BW_PMON_DIR = 116," in h
    assert '[BW_PMON_DIR]                   = "dir",' in c
    for ev in ("DIR_LOOKUP.SNP", "DIR_LOOKUP.NO_SNP", "DIR_UPDATE.HA", "DIR_UPDATE.TOR"):
        assert f'"{ev}"' in c
    assert 'strcmp(cfg.cha_group, "snoop") == 0' in p
    assert 'strcmp(cfg.cha_group, "dir") == 0' in p
    assert '{ "upi_flits", "uncore_upi",' in p


def _run_selftest(path):
    r = subprocess.run([sys.executable, path, "--selftest"], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    assert "selftest OK" in r.stdout


def test_runner_selftest():
    _run_selftest(RUNNER)


def test_reducer_selftest():
    _run_selftest(REDUCER)


def test_runner_cells_and_frozen_p50s():
    spec = importlib.util.spec_from_file_location("run_ntw_nail", RUNNER)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    assert len(mod.cells("ABC")) == 69 and len(mod.cells("DE")) == 12
    # the frozen p50s the `none` cells must reproduce (2026-09-03 / 09-05)
    assert mod.FROZEN_P50[("s1mem", "nt")] == 145.5
    assert mod.FROZEN_P50[("s0mem", "nt")] == 299.5
    assert mod.FAMILY_M_FIT == 13
