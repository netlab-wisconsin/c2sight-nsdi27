import importlib.util
from collections import Counter
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("ntw1234", ROOT / "python/experiments/host_ntw/run_path1234_ntw.py")
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


def test_complete_matrix():
    rows = m.matrix()
    assert Counter(r['phase'] for r in rows) == dict(lat=24, sat=120, extended=36, fence=48, residency=24)
    assert len({(r['phase'], m.case_id(r)) for r in rows}) == 252
    assert {(r['path'], r['payload_bytes']) for r in rows} == {(p, b) for p in m.PATHS for b in (32, 64)}


def test_topology_and_physical_core_counts():
    for r in m.matrix():
        assert len(set(r['issuer_cpus'])) == r['threads']
        assert not set(r['issuer_cpus']) & set(r['holder_cpus'])
        assert r['home_node'] == (0 if r['path'] == 'P4_I' else 1)
        assert all(32 <= c < 64 for c in r['issuer_cpus'])
    assert m.placement('P3_M', 32)['holder_cpus'] == list(range(16))


def test_partial_command_and_witness():
    c = m.cell('sat', 'P3_M', 'NTW', 32)
    cmd = m.command(c, Path('/tmp/no_execution'))
    assert cmd[cmd.index('--nt-payload-bytes')+1] == '32'
    assert cmd[cmd.index('--target')+1] == 'dram:1'
    cmd = m.command(dict(c, phase='witness'), Path('/tmp/no_execution'))
    assert '--nt' not in cmd and '--nt-payload-bytes' not in cmd
    assert cmd[cmd.index('--core-set')+1] == 'remote'
    for path in ('P2_I','P4_I'):
        assert '--repeat-invalidate' in m.command(m.cell('sat',path,'NTW'),Path('/tmp/no_execution'))


def test_invalid_payload_and_invalidate_cli():
    for args in [('--nt-payload-bytes','16'),('--repeat-invalidate',)]:
        r=subprocess.run([str(ROOT/'bin/bw_run'),*args],capture_output=True,text=True)
        assert r.returncode != 0


def test_fence_cadence_is_not_reset_by_allocator_segments():
    source=(ROOT/'src/bandwidth/bw_host.c').read_text()
    # Both continuous and lockstep writers must count across 4K segments.
    assert source.count('((pass_blocks + 1) * BW_BLK) %') == 2
    assert '((b + 1) * BW_BLK) %' not in source
    for function in ('bw_stream_fn', 'bw_stream_cold_fn'):
        body=source.split('static void *'+function,1)[1].split('\nstatic ',1)[0]
        start=body.index('uint64_t pass_blocks = 0;')
        assert start < body.index('for (int s = 0;',start) < body.index('pass_blocks++;',start)


def test_production_partial_writer_preserves_bytes(tmp_path):
    exe = tmp_path / 'ntw_payload_test'
    subprocess.run(['gcc', '-O2', '-D_GNU_SOURCE', '-std=c11', '-mavx2', '-pthread',
                    '-ffunction-sections', '-fdata-sections', '-I.', '-Iinclude',
                    'tests/unit/ntw_payload_test.c', '-Wl,--gc-sections', '-o', str(exe)], cwd=ROOT, check=True)
    subprocess.run([str(exe)], check=True)


def test_partial_payload_rate(tmp_path):
    import csv
    c = m.cell('sat', 'P2_I', 'NTW')
    with (tmp_path/'bw.csv').open('w') as f:
        w=csv.DictWriter(f,fieldnames=['notes','completed_ops','seconds']); w.writeheader()
        w.writerow(dict(notes='threads=1;cpus=48;node=1;repeat_rounds=50;err=0;nt_payload_bytes=32;repeat_invalidate=1;rep_wall_s=2;rep_setup_s=1;skew=1',
                        completed_ops=50*c['window_bytes']//64,seconds=1))
    r=m.read_result(c,tmp_path)
    assert r['payload_gbs']*2 == r['line_gbs']
    assert r['wall_payload_gbs']*2 == r['payload_gbs']


def test_reducer_keeps_profiles_and_excludes_short_attempts():
    spec=importlib.util.spec_from_file_location('ntw_reduce', ROOT/'python/experiments/host_ntw/reduce_path1234_ntw.py')
    reducer=importlib.util.module_from_spec(spec); spec.loader.exec_module(reducer)
    base=dict(m.cell('sat','P2_I','NTW'),returncode=0,attempt=1,duration_ok=True)
    rows=[base,dict(base,attempt=2,duration_ok=False),dict(base,phase='fence',fence_bytes=65536)]
    accepted=reducer.accepted(rows)
    assert len(accepted)==2 and all(r['attempt']==1 for r in accepted)
