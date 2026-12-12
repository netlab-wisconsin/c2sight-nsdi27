#!/usr/bin/env python3
"""Independent, non-cherry-picked holder-source replays after performance run.

Three calls for each holder path, N=1/16, window=4/16MiB. All retained.
This does not turn load-retired counts into NT-store mechanism evidence.
"""
import argparse
import fcntl
import json
from pathlib import Path
from statistics import median
import time

from run_path1234_ntw import ROOT, PrefetchBracket, cell, run_one, save, sha


def main():
    ap=argparse.ArgumentParser(); ap.add_argument('campaign'); args=ap.parse_args()
    campaign=Path(args.campaign).resolve(); out=campaign/'source_verification'
    with (ROOT/'log/gdir_bw_lat/.rig.lock').open('a+') as lock:
        print('Waiting for exclusive rig lock for independent source replays',flush=True)
        fcntl.flock(lock,fcntl.LOCK_EX)
        parent=json.loads((campaign/'manifest.json').read_text())
        if parent['status']!='complete': raise SystemExit('REFUSED: performance campaign is not complete')
        if parent['binary_sha256']['bw_run']!=sha(ROOT/'bin/bw_run'): raise SystemExit('REFUSED: binary changed')
        out.mkdir(exist_ok=True)
        if (out/'manifest.json').exists(): raise SystemExit('REFUSED: source verification already exists')
        pf=PrefetchBracket(arm_all=True)
        result=dict(status='running',prefetch_before=pf.read_all(),records=[],groups=[],
                    started_utc=time.strftime('%Y-%m-%dT%H:%M:%SZ',time.gmtime()),
                    rule='All 3 calls, full core coverage and median fwd/op >=0.8; otherwise state_unverified')
        try:
            pf.arm()
            for path in ('P1_M','P3_M'):
                for window in (4<<20,16<<20):
                    for n in (1,16):
                        group=[]
                        for rep in (1,2,3):
                            r=run_one(cell('witness',path,'NTWF',n,rep,window),out,rounds=200)
                            result['records'].append(r); group.append(r)
                            save(out/'manifest.json',result)
                        v=[float(r['notes'].get('fwd_per_op',0)) for r in group]
                        full=all(int(r['notes'].get('core_ncpu',0))==n for r in group)
                        result['groups'].append(dict(path=path,window_bytes=window,threads=n,
                            fwd_per_op=v,median_fwd_per_op=median(v),full_core_coverage=full,
                            status='dominant_core_forward' if full and median(v)>=.8 else 'state_unverified'))
            result['status']='complete'
        finally:
            pf.restore(); result['prefetch_restore_mismatches']=pf.verify()
            result['finished_utc']=time.strftime('%Y-%m-%dT%H:%M:%SZ',time.gmtime())
            save(out/'manifest.json',result)
        print(json.dumps(result['groups'],indent=2),flush=True)


if __name__=='__main__': main()
