#!/usr/bin/env python3
"""Reduce only validated calls; keep fence/window profiles separate."""
import argparse
from collections import defaultdict
import csv
import json
from pathlib import Path
from statistics import median

PERF = ('lat', 'sat', 'extended', 'fence', 'residency', 'fence_followup')
KEYS = ('phase', 'path', 'arm', 'threads', 'window_bytes', 'fence_bytes')


def accepted(records):
    latest = {}
    for r in records:
        if r['phase'] not in PERF or r.get('returncode') != 0: continue
        if r['phase'] != 'lat' and not r.get('duration_ok'): continue
        key = tuple(r[k] for k in KEYS) + (r['rep'],)
        if key not in latest or r['attempt'] > latest[key]['attempt']:
            latest[key] = r
    return list(latest.values())


def reduce_rows(records):
    groups = defaultdict(list)
    for r in accepted(records): groups[tuple(r[k] for k in KEYS)].append(r)
    output = []
    for key, group in sorted(groups.items()):
        row = dict(zip(KEYS, key)); row['reps'] = len(group)
        row['payload_bytes'] = group[0]['payload_bytes']
        metric = 'corrected_p50_ns' if key[0] == 'lat' else 'payload_gbs'
        metrics = ('raw_p50_ns', 'frame_p50_ns', 'corrected_p50_ns', 'p95_ns') if key[0] == 'lat' else (
            'payload_gbs', 'line_gbs', 'mops', 'wall_payload_gbs', 'active_s', 'setup_s', 'wall_s', 'skew')
        for name in metrics:
            vals = [r[name] for r in group]
            row[name] = median(vals)
            row[name+'_min'] = min(vals); row[name+'_max'] = max(vals)
        row['spread'] = (row[metric+'_max']-row[metric+'_min'])/row[metric]
        row['unstable'] = row['spread'] > .1
        row['enough_reps'] = len(group) >= (5 if row['unstable'] else 3)
        row['sources'] = [r['source'] for r in sorted(group, key=lambda x:x['rep'])]
        if key[0] == 'lat': row['samples'] = sum(r['samples'] for r in group)
        output.append(row)
    return output


def write_csv(path, rows):
    if not rows: return
    fields = list(dict.fromkeys(k for r in rows for k in r if k != 'notes'))
    with path.open('w') as f:
        w = csv.DictWriter(f, fieldnames=fields, extrasaction='ignore'); w.writeheader()
        for r in rows:
            w.writerow({k:json.dumps(v) if isinstance(v, (list, dict)) else v for k,v in r.items()})


def summarize(rows):
    result = []
    for path in ('P1_M','P2_I','P3_M','P4_I'):
        for arm in ('NTWF','NTW'):
            lat = [r for r in rows if r['phase']=='lat' and r['path']==path and r['arm']==arm]
            sat = [r for r in rows if r['phase']=='sat' and r['path']==path and r['arm']==arm]
            if not lat or not sat: continue
            peak = max(sat, key=lambda r:r['payload_gbs']); l = lat[0]
            result.append(dict(path=path, arm=arm, payload_bytes=l['payload_bytes'],
                lat_p50_ns=l['corrected_p50_ns'], lat_rep_min_ns=l['corrected_p50_ns_min'],
                lat_rep_max_ns=l['corrected_p50_ns_max'], lat_reps=l['reps'], lat_samples=l['samples'],
                matched_best_payload_gbs=peak['payload_gbs'], matched_best_mops=peak['mops'],
                peak_threads=peak['threads'], peak_wall_payload_gbs=peak['wall_payload_gbs'],
                lat_unstable=l['unstable'], peak_unstable=peak['unstable'],
                peak_scope='best observed; 16MiB window, 4KiB SFENCE, N<=16'))
    return result


def plot(rows, out, source_warnings=()):
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    fig,ax=plt.subplots(figsize=(8,4),layout='constrained')
    for offset,arm in ((-.18,'NTWF'),(.18,'NTW')):
        points=[next((r for r in rows if r['phase']=='lat' and r['path']==p and r['arm']==arm),None)
                for p in ('P1_M','P2_I','P3_M','P4_I')]
        if any(p is None for p in points): continue
        y=[r['corrected_p50_ns'] for r in points]
        err=[[r['corrected_p50_ns']-r['corrected_p50_ns_min'] for r in points],
             [r['corrected_p50_ns_max']-r['corrected_p50_ns'] for r in points]]
        ax.bar([i+offset for i in range(4)],y,width=.34,yerr=err,capsize=4,
               label=f'{arm} ({64 if arm=="NTWF" else 32} B)')
    ax.set_xticks(range(4),('P1_M','P2_I','P3_M','P4_I')); ax.set_ylabel('Single-op latency (ns)')
    ax.set_title('Median of per-call p50; bars span call p50 range'); ax.legend()
    ax.grid(axis='y',alpha=.25)
    fig.savefig(out/'latency.png',dpi=180); fig.savefig(out/'latency.pdf'); plt.close(fig)
    for profile, phases in [('matched',('sat',)), ('extended',('extended',)),
                            ('fence',('sat','fence','fence_followup')), ('residency',('residency',))]:
        fig, axes = plt.subplots(2,2,figsize=(10,7),layout='constrained')
        for ax,path in zip(axes.flat,('P1_M','P2_I','P3_M','P4_I')):
            group=defaultdict(list)
            for r in rows:
                if r['phase'] in phases and r['path']==path:
                    group[(r['arm'],r['fence_bytes'],r['window_bytes'])].append(r)
            for (arm,fence,window), points in sorted(group.items()):
                points.sort(key=lambda x:x['threads'])
                x=[r['threads'] for r in points]; y=[r['payload_gbs'] for r in points]
                errors=[[r['payload_gbs']-r['payload_gbs_min'] for r in points],
                        [r['payload_gbs_max']-r['payload_gbs'] for r in points]]
                label=f'{arm} ({64 if arm=="NTWF" else 32} B)'
                if profile=='fence': label+=f', fence {fence//1024 if fence else "pass"}'+(' KiB' if fence else '')
                if profile in ('extended','fence'): label+=f', {window//(1<<20)} MiB'
                ax.errorbar(x,y,yerr=errors,marker='o',capsize=3,label=label,
                            color='#1f77b4' if arm=='NTWF' else '#ff7f0e',
                            linestyle='-' if fence==4096 else '--' if fence==65536 else ':')
            ax.set_title(path + (' (source gate unresolved)' if path in source_warnings else ''))
            ax.set_xlabel('Issuer physical cores'); ax.set_ylabel('Payload GB/s (active)')
            ax.set_ylim(bottom=0); ax.grid(alpha=.25)
            if group: ax.legend(fontsize=7)
        fig.suptitle(f'Host NT writes: {profile}; median of reps, range bars')
        fig.savefig(out/f'sat_{profile}.png',dpi=180); fig.savefig(out/f'sat_{profile}.pdf'); plt.close(fig)


def main():
    ap=argparse.ArgumentParser(); ap.add_argument('campaign'); ap.add_argument('--no-plots',action='store_true')
    args=ap.parse_args(); campaign=Path(args.campaign)
    m=json.loads((campaign/'manifest.json').read_text()); out=campaign/'analysis'; out.mkdir(exist_ok=True)
    records=m.get('records',[]); rows=reduce_rows(records); summary=summarize(rows)
    write_csv(out/'all_attempts.csv',records)
    write_csv(out/'summary.csv',accepted(records)); write_csv(out/'groups.csv',rows); write_csv(out/'eight_corners.csv',summary)
    write_csv(out/'latency.csv',[r for r in rows if r['phase']=='lat'])
    profiles=defaultdict(list)
    for r in rows:
        if r['phase']!='lat':
            profiles[tuple(r[k] for k in ('phase','path','arm','window_bytes','fence_bytes'))].append(r)
    write_csv(out/'profile_peaks.csv',[max(group,key=lambda r:r['payload_gbs']) for group in profiles.values()])
    (out/'groups.json').write_text(json.dumps(rows,indent=2)+'\n')
    by_key={tuple(r[k] for k in KEYS)+(r['rep'],) for r in accepted(records)}
    missing=[c for c in m['cells']+m.get('fence_followup_cells',[]) if tuple(c[k] for k in KEYS)+(c['rep'],) not in by_key]
    witness=[{k:r.get(k) for k in ('path','threads','source_witness','source')} for r in records if r['phase']=='witness']
    audit=dict(campaign_status=m['status'],accepted_cells=len(accepted(records)),
        latency_samples=sum(r['samples'] for r in accepted(records) if r['phase']=='lat'),
        missing_cells=missing,insufficient_groups=[r for r in rows if not r['enough_reps']],
        unstable_groups=[{k:r[k] for k in KEYS+('spread','reps')} for r in rows if r['unstable']],
        witness=witness,prefetch_restore_mismatches=m.get('prefetch_restore_mismatches'),
        uncore_unchanged=m.get('uncore_before')==m.get('uncore_after'))
    verification=campaign/'source_verification/manifest.json'
    if verification.exists():
        v=json.loads(verification.read_text())
        audit['independent_source_verification']=dict(status=v['status'],groups=v['groups'],
            prefetch_restore_mismatches=v.get('prefetch_restore_mismatches'))
    (out/'audit.json').write_text(json.dumps(audit,indent=2)+'\n')
    lines=['# Four-path NTW results', '', f'Campaign status: {m["status"]}.',
           f'Accepted performance calls: {audit["accepted_cells"]}; missing planned calls: {len(missing)}.',
           '', 'NTWF = full64; NTW = low32; both stride64. Latency subtracts only same-call empty-frame p50.',
           'BW is payload GB/s during active passes, not addressed-line BW or wall throughput.',
           'The matched table is best observed within N<=16, 16MiB, SFENCE every4KiB; not a hardware ceiling.', '',
           '| Path | Arm | Lat p50 ns (rep range) | Matched best GB/s | Mops/s | N | Wall GB/s |',
           '|---|---|---:|---:|---:|---:|---:|']
    for r in summary:
        lines.append(f'| {r["path"]} | {r["arm"]} | {r["lat_p50_ns"]:.1f} ({r["lat_rep_min_ns"]:.1f}–{r["lat_rep_max_ns"]:.1f}) | '
                     f'{r["matched_best_payload_gbs"]:.2f} | {r["matched_best_mops"]:.1f} | {r["peak_threads"]} | {r["peak_wall_payload_gbs"]:.2f} |')
    lines+=['',f'Groups still showing >10% range/median: {len(audit["unstable_groups"])}; see audit.json.',
            'P1_M/P3_M labels specify the holder setup protocol; inspect independent source gates in audit.json before claiming pure core-M residency.',
            'Source-witness read replays are separate from stores; no NT request/TOR/iMC-read classification is claimed.',
            'Extended windows and fence cadences remain separate in groups.csv and plots; do not join them into one curve.',
            'Legacy bw.csv notes rep_wall_gbs uses line-equivalent bytes; summary.csv wall_payload_gbs corrects partial payload.', '']
    (out/'README.md').write_text('\n'.join(lines))
    warnings={r['path'] for r in audit.get('independent_source_verification',{}).get('groups',[])
              if r['status']=='state_unverified'}
    if not args.no_plots: plot(rows,out,warnings)
    print('\n'.join(lines))


if __name__=='__main__': main()
