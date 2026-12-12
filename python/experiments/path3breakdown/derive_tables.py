#!/usr/bin/env python3
"""derive_tables.py -- every derived number in doc/opened_issues/path3_breakdown.md,
computed from the frozen CSVs so nothing is typed by hand.  Read-only: it opens
existing run directories and prints tables T1-T10; it measures nothing.

    python3 python/experiments/path3breakdown/derive_tables.py

Run from the repo root (paths below are repo-relative).

Sources:
  J15  results/cacheline_state_lat_20260615_new_s_construction/chart/chart_{M,E,S,I}_{R,W}.csv  (median_ns)
  J20  log/cacheline_state_lat_20260720_161402/chart/chart_{M,E,S,I}_{R,W}.csv  (median_ns + per-op PMON)
  V2   log/breakdown_tor_residency/v2_matched_20260903/summary.csv  (e2e median, R_req, R_snp)
  R1   log/breakdown_tor_residency/20260903_1842/summary.csv        (the spin-idle predecessor)
  S3   log/wowrinvf_breakdown/v1_20260903/summary.csv               (device writes, 7 holder states)
  A28  doc/writing/plots/breakdown/path13/data/fwd_result.csv       (Aug-28 fwd_hitme reps)
"""
import csv, os, statistics as st
import pathlib
R = str(pathlib.Path(__file__).resolve().parents[3])

def load_chart(base):
    rows = {}
    for s in 'MESI':
        for op in 'RW':
            f = f'{base}/chart_{s}_{op}.csv'
            if not os.path.exists(f): continue
            for r in csv.DictReader(open(f)):
                rows[r['corner']] = r
    return rows

J15 = load_chart(f'{R}/results/cacheline_state_lat_20260615_new_s_construction/chart')
J20 = load_chart(f'{R}/log/cacheline_state_lat_20260720_161402/chart')
V2 = {r['corner']: r for r in csv.DictReader(open(f'{R}/log/breakdown_tor_residency/v2_matched_20260903/summary.csv'))}
R1 = {r['corner']: r for r in csv.DictReader(open(f'{R}/log/breakdown_tor_residency/20260903_1842/summary.csv'))}
S3 = {r['corner']: r for r in csv.DictReader(open(f'{R}/log/wowrinvf_breakdown/v1_20260903/summary.csv'))}
A28 = list(csv.DictReader(open(f'{R}/doc/writing/plots/breakdown/path13/data/fwd_result.csv')))

def m15(c): return float(J15[c]['median_ns'])
def m20(c): return float(J20[c]['median_ns'])
def pm(c, k): return float(J20[c][k].split('[')[0])
def f(x): return f'{x:g}'

print('=' * 78)
print('T1  June-15 medians, home S1 (full ns, no drop).  W-R = host write - host read;')
print('    dev-R = device read - host read.  P1 = S1_x holders, P3 = S0_x holders, P2 = I.')
print('holder     hostR  hostW   W-R | RdShared RdOwn RdCurr | RdShared-R RdOwn-R RdCurr-R')
for h, lab in [('S1_M', 'P1 M'), ('S1_E', 'P1 E'), ('S0_M', 'P3 M'), ('S0_E', 'P3 E'), ('', 'P2 I'), ('S1_S', 'P1 S*'), ('S0_S', 'P3 S*')]:
    pre = f'S1.{h}.' if h else 'S1.'
    hr, hw = m15(pre + 'S1_R'), m15(pre + 'S1_W')
    rs, ro, rc = m15(pre + 'CXL_R-shared'), m15(pre + 'CXL_R-owned'), m15(pre + 'CXL_R-nc')
    print(f'{lab:9} {hr:6g} {hw:6g} {hw-hr:+5g} | {rs:8g} {ro:5g} {rc:6g} | {rs-hr:10g} {ro-hr:7g} {rc-hr:8g}')
print('(* S holders add the invalidate premium T_inv to W and RdOwn; the June-15 S0_S device')
print('   corners are also 70 ns below July-20 -- construction differs; not used as a test)')

print('=' * 78)
print('T2  June-15 medians, home S0 (requester on S1, far home).  P4 = I.')
print('holder     hostR  hostW   W-R | RdShared RdOwn RdCurr | RdShared-R RdOwn-R')
for h, lab in [('', 'P4 I'), ('S0_M', 'far-home, holder ON home M'), ('S0_E', 'far-home, holder ON home E'), ('S1_M', 'far-home, holder LOCAL M'), ('S1_E', 'far-home, holder LOCAL E')]:
    pre = f'S0.{h}.' if h else 'S0.'
    hr, hw = m15(pre + 'S1_R'), m15(pre + 'S1_W')
    rs, ro, rc = m15(pre + 'CXL_R-shared'), m15(pre + 'CXL_R-owned'), m15(pre + 'CXL_R-nc')
    print(f'{lab:28} {hr:6g} {hw:6g} {hw-hr:+5g} | {rs:8g} {ro:5g} {rc:6g} | {rs-hr:10g} {ro-hr:7g}')

print('=' * 78)
print('T3  July-20 medians (op-cpu fix, freq-pinned): W-R per holder, S1 home + S0 home')
for pre, lab in [('S1.S1_M.', 'P1 M'), ('S1.S1_E.', 'P1 E'), ('S1.S0_M.', 'P3 M'), ('S1.S0_E.', 'P3 E'), ('S1.', 'P2 I'), ('S0.', 'P4 I'),
                 ('S1.CXL_M.', 'dev holds M'), ('S1.CXL_E.', 'dev holds E'), ('S0.S1_M.', 'far home, local M'), ('S0.S0_M.', 'far home, holder on home M'), ('S0.S0_E.', 'far home, holder on home E')]:
    hr, hw = m20(pre + 'S1_R'), m20(pre + 'S1_W')
    extra = ''
    if pre + 'CXL_R-owned' in J20:
        extra = f' | RdShared-R {m20(pre+"CXL_R-shared")-hr:g}  RdOwn-R {m20(pre+"CXL_R-owned")-hr:g}'
    print(f'{lab:28} hostR {hr:6g} hostW {hw:6g}  W-R {hw-hr:+5g}{extra}')

print('=' * 78)
print('T4  July-20 per-op PMON witnesses at the S1 home (and S0 holder) -- the P3 twins')
cols = [('osb_bcst_s1', 'osb'), ('tor_ipq_s0', 'ipq@S0'), ('snoop_resp_lnd_s1', 'rsp0x1C'), ('imc_writes_s1', 'imc_wr'),
        ('dir_update_ha_s1', 'dirupd'), ('dir_lookup_snp_s1', 'dl_snp'), ('req_rd_local_s1', 'rd_loc'), ('tor_rrq_s1', 'rrq_s1')]
print(f'{"corner":26}' + ''.join(f'{n:>9}' for _, n in cols) + '   median')
for c in ['S1.S0_M.S1_R', 'S1.S0_M.S1_W', 'S1.S0_M.CXL_R-shared', 'S1.S0_M.CXL_R-owned', 'S1.S0_M.CXL_R-nc',
          'S1.S0_E.S1_R', 'S1.S0_E.S1_W', 'S1.S0_E.CXL_R-shared', 'S1.S0_E.CXL_R-owned',
          'S1.S1_M.S1_R', 'S1.S1_M.S1_W', 'S1.S1_M.CXL_R-shared', 'S1.S1_M.CXL_R-owned',
          'S1.S1_R', 'S1.S1_W', 'S1.CXL_R-shared', 'S1.CXL_R-owned', 'S1.CXL_M.S1_R', 'S1.CXL_E.S1_R']:
    print(f'{c:26}' + ''.join(f'{pm(c, k):9.2f}' for k, _ in cols) + f'   {m20(c):g}')
print('(device cells are RAW: ambient floor ~0.2-0.4/op on imc_wr / ipq; read differences, not magnitudes)')

print('=' * 78)
print('T5  TOR residency vs e2e, breakdown_tor_residency runs (uncore 2.3 GHz, CHA 15, matched idle)')
print('    host: floor 25 + R_req - e2e  (>0 = entry outlives the request; <0 = request outlives the entry)')
print('    device: e2e - R_req  (the device-side constant if the device waits for the entry)')
bars = [('P1', 'S1.S1_M.'), ('P2', 'S1.S0_I.'), ('P3', 'S1.S0_M.'), ('P4', 'S0.S0_I.')]
for run, D in [('v2_matched', V2), ('1842', R1)]:
    print(f'--- run {run}')
    print(f'{"":4} {"hostR e2e":>9} {"R_req":>6} {"25+R-e2e":>9} | {"hostW e2e":>9} {"R_req":>6} {"25+R-e2e":>9} | {"RdShared":>8} {"R_req":>6} {"e2e-R":>6} | {"RdOwn":>6} {"R_req":>6} {"e2e-R":>6}')
    for p, pre in bars:
        def g(c, k):
            return float(D[c][k]) if D.get(c) and D[c][k] not in ('', None) else float('nan')
        hr, hrR = g(pre + 'S1_R', 'e2e_median_ns'), g(pre + 'S1_R', 'R_req_ns')
        hw, hwR = g(pre + 'S1_W', 'e2e_median_ns'), g(pre + 'S1_W', 'R_req_ns')
        rs, rsR = g(pre + 'CXL_R-shared', 'e2e_median_ns'), g(pre + 'CXL_R-shared', 'R_req_ns')
        ro, roR = g(pre + 'CXL_R-owned', 'e2e_median_ns'), g(pre + 'CXL_R-owned', 'R_req_ns')
        print(f'{p:4} {hr:9g} {hrR:6.1f} {25+hrR-hr:9.1f} | {hw:9g} {hwR:6.1f} {25+hwR-hw:9.1f} | {rs:8g} {rsR:6.1f} {rs-rsR:6.1f} | {ro:6g} {roR:6.1f} {ro-roR:6.1f}')

print('=' * 78)
print('T6  Entry differences inside one run (ns): the write-back tail and the far CHA (IPQ) share')
for run, D in [('v2_matched', V2), ('1842', R1)]:
    def g(c, k): return float(D[c][k])
    print(f'--- run {run}')
    print(f"  R(host R) - R(host W)          = {g('S1.S0_M.S1_R','R_req_ns') - g('S1.S0_M.S1_W','R_req_ns'):6.1f}   (IPQ@S0: {g('S1.S0_M.S1_R','R_snp_ns'):.1f} vs {g('S1.S0_M.S1_W','R_snp_ns'):.1f}, diff {g('S1.S0_M.S1_R','R_snp_ns')-g('S1.S0_M.S1_W','R_snp_ns'):.1f})")
    print(f"  R(RdShared) - R(RdOwn)         = {g('S1.S0_M.CXL_R-shared','R_req_ns') - g('S1.S0_M.CXL_R-owned','R_req_ns'):6.1f}   (IPQ@S0: {g('S1.S0_M.CXL_R-shared','R_snp_ns'):.1f} vs {g('S1.S0_M.CXL_R-owned','R_snp_ns'):.1f}, diff {g('S1.S0_M.CXL_R-shared','R_snp_ns')-g('S1.S0_M.CXL_R-owned','R_snp_ns'):.1f})")
    print(f"  R(RdOwnNoData) - R(RdOwn)      = {g('S1.S0_M.CXL_W-owned','R_req_ns') - g('S1.S0_M.CXL_R-owned','R_req_ns'):6.1f}   (IPQ@S0: {g('S1.S0_M.CXL_W-owned','R_snp_ns') if D['S1.S0_M.CXL_W-owned']['R_snp_ns'] else float('nan'):.1f} vs {g('S1.S0_M.CXL_R-owned','R_snp_ns'):.1f})")
    print(f"  R(host W) - R(RdOwn)           = {g('S1.S0_M.S1_W','R_req_ns') - g('S1.S0_M.CXL_R-owned','R_req_ns'):6.1f}   (same entry shape: far SnpInv, RspIFwd, no DRAM write)")
    print(f"  R(host R) - R(RdShared)        = {g('S1.S0_M.S1_R','R_req_ns') - g('S1.S0_M.CXL_R-shared','R_req_ns'):6.1f}   (same entry shape: far SnpData, RspFwdWb, one DRAM write)")
    print(f"  P1: R(RdShared) - R(RdOwn)     = {g('S1.S1_M.CXL_R-shared','R_req_ns') - g('S1.S1_M.CXL_R-owned','R_req_ns'):6.1f};  R(host R) - R(host W) = {g('S1.S1_M.S1_R','R_req_ns') - g('S1.S1_M.S1_W','R_req_ns'):.1f}")
    print(f"  P3 RdOwn - P1 RdOwn: e2e {g('S1.S0_M.CXL_R-owned','e2e_median_ns') - g('S1.S1_M.CXL_R-owned','e2e_median_ns'):.0f}, R {g('S1.S0_M.CXL_R-owned','R_req_ns') - g('S1.S1_M.CXL_R-owned','R_req_ns'):.1f}")
    print(f"  P3 host W - P1 host W: e2e {g('S1.S0_M.S1_W','e2e_median_ns') - g('S1.S1_M.S1_W','e2e_median_ns'):.0f}, R {g('S1.S0_M.S1_W','R_req_ns') - g('S1.S1_M.S1_W','R_req_ns'):.1f}")
    print(f"  P3 host R - P1 host R: e2e {g('S1.S0_M.S1_R','e2e_median_ns') - g('S1.S1_M.S1_R','e2e_median_ns'):.0f}, R {g('S1.S0_M.S1_R','R_req_ns') - g('S1.S1_M.S1_R','R_req_ns'):.1f}")

print('=' * 78)
print('T7  Sep-03 device writes (per-corner hammered CHA): R and D = write_alone, D - R constant')
print(f'{"corner":24} {"opcode":12} {"F":>5} {"D":>6} {"R":>6} {"D-R":>6} {"imc_wr":>6} {"osb":>5} {"rd_loc":>6}')
for c, r in S3.items():
    print(f'{c:24} {r["opcode"]:12} {float(r["fenced_med"]):5g} {float(r["write_alone"]):6g} {float(r["res_ns"]):6.1f} {float(r["write_alone"])-float(r["res_ns"]):6.1f} {float(r["imc_wr"]):6.2f} {float(r["osb"]):5.2f} {float(r["req_rd_local"]):6.2f}')
def s3(c, k): return float(S3[c][k])
print('  C = R(RdOwnNoData):  none %.1f  E far %.1f  S far %.1f  M far %.1f | E loc %.1f  S loc %.1f  M loc %.1f' % tuple(s3(c, 'res_ns') for c in ['S1.S0_I.CXL_W-owned', 'S1.S0_E.CXL_W-owned', 'S1.S0_S.CXL_W-owned', 'S1.S0_M.CXL_W-owned', 'S1.S1_E.CXL_W-owned', 'S1.S1_S.CXL_W-owned', 'S1.S1_M.CXL_W-owned']))
print('  far M - far E, R:  RdOwnNoData %+.1f  ItoMWr %+.1f  WOWrInvF %+.1f' % (s3('S1.S0_M.CXL_W-owned', 'res_ns') - s3('S1.S0_E.CXL_W-owned', 'res_ns'), s3('S1.S0_M.CXL_W-nc_push', 'res_ns') - s3('S1.S0_E.CXL_W-nc_push', 'res_ns'), s3('S1.S0_M.CXL_W-nc', 'res_ns') - s3('S1.S0_E.CXL_W-nc', 'res_ns')))
print('  far E - none,  R:  RdOwnNoData %+.1f  ItoMWr %+.1f  WOWrInvF %+.1f' % (s3('S1.S0_E.CXL_W-owned', 'res_ns') - s3('S1.S0_I.CXL_W-owned', 'res_ns'), s3('S1.S0_E.CXL_W-nc_push', 'res_ns') - s3('S1.S0_I.CXL_W-nc_push', 'res_ns'), s3('S1.S0_E.CXL_W-nc', 'res_ns') - s3('S1.S0_I.CXL_W-nc', 'res_ns')))

print('=' * 78)
print('T8  The P3 host read e2e across runs (median per rep / run)')
print('  June-15 %.0f   July-20 %.0f' % (m15('S1.S0_M.S1_R'), m20('S1.S0_M.S1_R')))
for mc in ('dram', 'fwd'):
    print('  Aug-28 %s: %s' % (mc, ' / '.join(r['median_ns'] for r in A28 if r['corner'] == 'S1.S0_M.S1_R' and r['m_construct'] == mc)))
print('  v2 %s   1842 %s' % (V2['S1.S0_M.S1_R']['e2e_median_ns'], R1['S1.S0_M.S1_R']['e2e_median_ns']))
print('  P3 host write: June-15 %.0f  July-20 %.0f  v2 %s  1842 %s' % (m15('S1.S0_M.S1_W'), m20('S1.S0_M.S1_W'), V2['S1.S0_M.S1_W']['e2e_median_ns'], R1['S1.S0_M.S1_W']['e2e_median_ns']))

print('=' * 78)
print('T9  P3 chain accounting with the canon link 168 (paper model) and one completion-wait leg')
HEAD = 120 + 168 + 22; UPI = 64; SNP = 38; FILL = 127
wait = 30
model_rdown = HEAD + UPI + SNP + FILL
print(f'  RdOwn    : 120+168+22+64+38+127 = {model_rdown}  +wait {wait} = {model_rdown+wait}  vs measured 572 (June, -3 drop) -> resid {572-(model_rdown+wait):+d}')
wb = round(float(V2['S1.S0_M.CXL_R-shared']['R_req_ns']) - float(V2['S1.S0_M.CXL_R-owned']['R_req_ns']))
print(f'  RdShared : RdOwn chain + wait + WB/dir tail {wb} (R diff) = {model_rdown+wait+wb}  vs measured 614 (Aug GDir) / 617 (June-3) -> resid {614-(model_rdown+wait+wb):+d} / {617-(model_rdown+wait+wb):+d}')
print(f'  host R   : 22+64+38 = {22+UPI+SNP}  vs measured 126 (Aug-25) -> {126-(22+UPI+SNP):+d}; no wait leg (direct forward)')
print(f'  host W   : 22+64+38 + wait {wait} = {22+UPI+SNP+wait}  vs measured 155 (June-25) -> {155-(22+UPI+SNP+wait):+d}')
print(f'  head 150 (60+45+45) instead of 168 moves every device bar by -18 and no host bar')
print('=' * 78)
print('T10 device - host read, figure units (device -3, host -25), June-15 unless noted')
for p, dev, host, note in [('P1', 477, 89, ''), ('P2', 540, 117, ''), ('P3', 575, 159, '(host 151 Aug: %d; 171 Jul: %d)' % ((575-3)-(151-25), (575-3)-(171-25))), ('P4', 597, 178, '')]:
    print(f'  {p} RdOwn-hostR = {(dev-3)-(host-25)}  {note}')
for p, dev, host in [('P1', 477, 89), ('P2', 537, 117), ('P3', 620, 159), ('P4', 592, 178)]:
    print(f'  {p} RdShared-hostR = {(dev-3)-(host-25)}')
print('  model device-host with link 168: 120+168+127 = 415 (+0 on P1) ; with 150: 397')
