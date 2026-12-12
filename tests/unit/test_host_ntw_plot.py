import importlib.util
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('host_ntw_plot', ROOT/'doc/writing/plots/breakdown/host_ntw/integrate.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


def test_all_eight_observations_and_display_frame():
    data = m.observations()
    assert data['samples'] == 348160
    assert data['campaign'].endswith('20260912_full_partial_v4')
    expected = {'P1_M': (233, 234), 'P2_I': (269, 235), 'P3_M': (339, 321), 'P4_I': (684, 550)}
    assert sum(len(a['reps']) for p in data['paths'].values() for a in p.values()) == 34
    for path, pair in expected.items():
        for arm, shown in zip(('NTW', 'NTWF'), pair):
            row = data['paths'][path][arm]
            assert row['display_ns'] == shown == row['measured_ns'] - 25
            assert all(r['source'].startswith(data['campaign']+'/lat/') for r in row['reps'])


def test_adapter_adds_both_widths_without_borrowing_tor_or_partial_models():
    for path in (1, 2, 3, 4):
        bars = [dict(path=path, name='Host', opcode='W', corner='old_W')]
        if path in (2, 4):
            bars.append(dict(path=path, name='Host', opcode='NTW', segs=[('tor',22)],
                             par=[], model=22, nt_res_ns=125, nested_res_ns=89))
        result = m.update_bars(bars, regime_dict=path in (1, 3))
        assert [r['opcode'] for r in result] == ['W','NTW','NTWF']
        partial, full = result[1:]
        assert partial['no_model'] and partial['segs'] == []
        assert full['no_model'] == (path == 3)
        for r in (partial, full):
            assert r['tor_label'] == '' and r['nt_res_ns'] is None and r['nested_res_ns'] is None
            assert r['source_run'] == m.CAMPAIGN
        assert len(bars) == (2 if path in (2,4) else 1)  # input not extended in-place
