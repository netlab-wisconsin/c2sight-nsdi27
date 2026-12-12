#!/usr/bin/env python3
"""wowrinvf_breakdown v1 reducer: per corner, the calibrated home-CHA per-op
figures (new PASS_N/PASS_O + the usual), the device TOR residency, the fenced
median, and the write's own AW->B time from the TGEN trace."""
import csv, glob, os, re, statistics, sys

RUN = sys.argv[1]
UNCORE_GHZ = float(sys.argv[2]) if len(sys.argv) > 2 else 2.3
PLD_NS = 2.5   # 400 MHz trace timer

CAL = re.compile(r'^\s+(\S+)\s+[\d.]+\s+s[\d.]+\[\d+,\d+\]\s+S\dC-?\d+\s+[\d.]+\s+s[\d.]+\[\d+,\d+\]\s+'
                 r'C(-?\d+)\s+([\d.]+)\s+s([\d.]+)\[([\d.]+),([\d.]+)\]?\s+'
                 r'C(-?\d+)\s+([\d.]+)\s+s([\d.]+)\[([\d.]+),([\d.]+)')
BANNER = re.compile(r'calibrated home CHA index \[[^\]]+\]:\s*C(-?\d+)\s+\(home socket S(\d)')

def parse_rpt(path):
    figs = {}; home_sock = None; home_cha = None; timed = None
    for line in open(path, errors='replace'):
        m = BANNER.search(line)
        if m: home_cha, home_sock = int(m.group(1)), int(m.group(2)); continue
        m = re.search(r'timed: samples=(\d+) median_ns=([\d.]+) min_ns=(\d+) max_ns=(\d+)', line)
        if m: timed = (int(m.group(1)), float(m.group(2)), int(m.group(3)), int(m.group(4))); continue
        m = CAL.match(line)
        if m:
            name = m.group(1)
            figs[name] = {'s0': (float(m.group(3)), float(m.group(5)), float(m.group(6))),
                          's1': (float(m.group(8)), float(m.group(10)), float(m.group(11)))}
    return figs, home_sock, home_cha, timed

def trace_write_latency(out_dir, hint_code, phase='measure'):
    """median of t(B)-t(AW) over TGEN issue/complete pairs in the given phase with this hint."""
    tr = glob.glob(os.path.join(out_dir, 'trace_*.csv'))
    ph = glob.glob(os.path.join(out_dir, 'phases_*.csv'))
    if not tr: return None
    t0 = t1 = None
    if ph:
        for r in csv.DictReader(open(ph[0])):
            if r['phase'] == phase: t0, t1 = int(r['t_start_cycles']), int(r['t_end_cycles'])
    issues = {}; lats = []
    for r in csv.DictReader(open(tr[0])):
        if r['source'] != 'TGEN': continue
        ts = int(r['ts_cycles'])
        if t0 is not None and not (t0 <= ts <= t1): continue
        det = r['detail']
        if r['dir'] != '1': continue          # writes only
        key = r['id']
        if r['sub'] == '0':
            mh = re.search(r'hint=0x([0-9a-fA-F]+)', det)
            if mh and hint_code is not None and int(mh.group(1), 16) != hint_code: continue
            issues[key] = ts
        elif r['sub'] == '1' and key in issues:
            lats.append((ts - issues.pop(key)) * PLD_NS)
    if not lats: return None
    lats.sort()
    return (len(lats), statistics.median(lats), lats[0], lats[-1])

HINT = {'nc': 0, 'owned': 1, 'nc_push': 2}
OPC  = {'nc': 'WOWrInvF', 'nc_push': 'ItoMWr', 'owned': 'RdOwnNoData'}
rows = []
for d in sorted(glob.glob(os.path.join(RUN, 'S1.*'))):
    if not os.path.isdir(d): continue
    name = os.path.basename(d)
    hint = name.split('-')[-1]
    rpts = [p for p in glob.glob(os.path.join(d, '*.rpt')) if 'calib' not in p]
    if not rpts: continue
    figs, hs, hc, timed = parse_rpt(rpts[0])
    sk = 's%d' % hs if hs is not None else 's1'
    def f(k): return figs.get(k, {}).get(sk, (float('nan'),)*3)[0]
    occ, ins, clk = f('tor_occ_prq'), f('tor_ins_prq'), f('tor_clk_prq')
    res_ns = occ / ins / UNCORE_GHZ if ins and ins > 0 else float('nan')
    lat = statistics.median(float(r['latency_ns']) for r in csv.DictReader(open(os.path.join(d, 'latencies.csv')))) \
          if os.path.exists(os.path.join(d, 'latencies.csv')) else float('nan')
    tw = trace_write_latency(d, HINT.get(hint))
    tb = trace_write_latency(d, 3)                    # the barrier that follows each measured write
    tbf = trace_write_latency(d, 3, phase='control')  # an idle barrier: the floor
    rows.append(dict(corner=name, opcode=OPC.get(hint, hint), home=f'S{hs}C{hc}', fenced_med=lat,
                     trace_n=tw[0] if tw else 0, write_alone=tw[1] if tw else float('nan'),
                     write_alone_min=tw[2] if tw else float('nan'), write_alone_max=tw[3] if tw else float('nan'),
                     barrier=tb[1] if tb else float('nan'), barrier_floor=tbf[1] if tbf else float('nan'),
                     res_ns=res_ns, occ=occ, ins=ins,
                     prq0_rej=f('prq0_rej'), prq1_rej=f('prq1_rej'), rxc_ins_prq=f('rxc_ins_prq'), rxc_ins_prqrej=f('rxc_ins_prqrej'),
                     req_wr_local=f('req_wr_local'), req_rd_local=f('req_rd_local'), snoops=f('snoops_sent_all'),
                     osb=f('osb_bcst'), dir_snp=f('dir_lookup_snp'), dir_nosnp=f('dir_lookup_nosnp'), hitme=f('hitme_hit'),
                     sf_e=f('sf_e'), sf_s=f('sf_s'), tor_all=f('tor_all'), tor_ia=f('tor_ia_hit') + f('tor_ia_miss'),
                     imc_wr=f('imc_writes'), imc_rd=f('imc_reads')))
cols = ['corner','opcode','home','fenced_med','write_alone','write_alone_min','write_alone_max','barrier','barrier_floor','trace_n','res_ns','ins','prq0_rej','prq1_rej','rxc_ins_prq','rxc_ins_prqrej',
        'req_wr_local','req_rd_local','imc_wr','snoops','osb','dir_snp','hitme','sf_e','sf_s','tor_all','tor_ia']
print(','.join(cols))
for r in rows:
    print(','.join(f"{r[c]:.2f}" if isinstance(r[c], float) else str(r[c]) for c in cols))
with open(os.path.join(RUN, 'summary.csv'), 'w') as fo:
    w = csv.DictWriter(fo, fieldnames=list(rows[0].keys()) if rows else cols); w.writeheader()
    for r in rows: w.writerow(r)
