#!/usr/bin/env python3
"""Four-path full/partial host NTW saturation + unloaded latency campaign."""
import argparse
import csv
import fcntl
import hashlib
import json
import math
import os
from pathlib import Path
import random
import signal
from statistics import median
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "python/lib"))
from prefetch_msr import PrefetchBracket

SPEC = "doc/specs/2026-09-12-path1234-host-ntw-sat-lat-ds.zh.md"
PATHS = ("P1_M", "P2_I", "P3_M", "P4_I")
ARMS = {"NTWF": 64, "NTW": 32}
MIB = 1 << 20


def placement(path, n):
    if path not in PATHS or n < 1 or n > (16 if path == "P1_M" else 32):
        raise ValueError("invalid path / physical-core count")
    holders = list(range(32, 48)) if path == "P1_M" else list(range(16)) if path == "P3_M" else []
    issuers = (list(range(48, 64)) if n <= 16 else list(range(32, 64)))[:n]
    assert len(issuers) == n and not (set(holders) & set(issuers))
    return dict(home_node=0 if path == "P4_I" else 1,
                issuer_cpus=issuers, holder_cpus=holders)


def cell(phase, path, arm, n=1, rep=1, window=16*MIB, fence=4096):
    return dict(phase=phase, path=path, arm=arm, payload_bytes=ARMS[arm],
                threads=n, rep=rep, window_bytes=window, fence_bytes=fence,
                **placement(path, n))


def matrix():
    rows = []
    for path in PATHS:
        for arm in ARMS:
            for rep in (1, 2, 3):
                rows.append(cell("lat", path, arm, rep=rep, window=64*1024))
                for n in (1, 2, 4, 8, 16): rows.append(cell("sat", path, arm, n, rep))
                if path != "P1_M":
                    for n in (24, 32):
                        rows.append(cell("extended", path, arm, n, rep,
                                         16*MIB if path == "P3_M" else 512*MIB))
                for f in (65536, 0): rows.append(cell("fence", path, arm, 16, rep, fence=f))
                if path in ("P1_M", "P3_M"):
                    for n in (1, 16): rows.append(cell("residency", path, arm, n, rep, 4*MIB))
    assert len(rows) == 252
    return rows


def command(c, directory, rounds=50, samples=10240):
    if c["phase"] in ("lat", "smoke"):
        return [str(ROOT / "bin/host_ntw_probe"), "--path", c["path"],
                "--payload-bytes", str(c["payload_bytes"]), "--probe-cpu", "48",
                "--holder-cpu", "0" if c["path"] == "P3_M" else "32",
                "--home-node", str(c["home_node"]), "--samples", str(samples),
                "--verify", "1" if c["phase"] == "smoke" else "0",
                "--out-dir", str(directory)]
    holders = c["holder_cpus"]
    setup = "host_dirty_split:16:" + ",".join(map(str, holders)) if holders else "none"
    cmd = [str(ROOT / "bin/bw_run"), "--actor", "host", "--dir", "wr", "--nt",
           "--nt-payload-bytes", str(c["payload_bytes"]), "--target", f"dram:{c['home_node']}",
           "--op-socket", "1", "--setup", setup, "--repeat-with-setup", str(rounds),
           "--repeat-warmup-ms", "1000", "--ws-bytes", str(c["window_bytes"]),
           "--window-bytes", str(c["window_bytes"]), "--cpus", ",".join(map(str,c["issuer_cpus"])),
           "--threads", str(c["threads"]), "--conductor-cpu", "31",
           "--nt-fence-bytes", str(c["fence_bytes"] or c["window_bytes"]),
           "--case", case_id(c), "--csv", str(directory / "bw.csv")]
    if not holders: cmd.append('--repeat-invalidate')
    if c["phase"] == "witness":
        at = cmd.index("--dir"); cmd[at+1] = "rd"
        for flag, width in [("--nt",1), ("--nt-payload-bytes",2),("--nt-fence-bytes",2)]:
            at=cmd.index(flag); del cmd[at:at+width]
        cmd += ["--core-pmon", "--core-set", "remote" if c["path"] == "P3_M" else "xsnp", "--imc"]
    return cmd


def case_id(c):
    return f"{c['path']}.{c['arm']}.n{c['threads']}.w{c['window_bytes']}.f{c['fence_bytes']}.r{c['rep']}"


def notes(text):
    return dict(s.split("=",1) for s in text.split(";") if "=" in s)


def read_result(c, d):
    if c["phase"] in ("lat", "smoke"):
        rows=list(csv.DictReader((d/"result.csv").open()))
        manifest=json.loads((d/"manifest.json").read_text())
        assert rows and len({r['sample_id'] for r in rows})==len(rows)
        assert manifest['payload_bytes']==c['payload_bytes'] and not manifest['dry_run']
        assert {int(r['tsc_aux']) & 4095 for r in rows}=={48}
        if c['phase']=='smoke': assert manifest['byte_check']=='PASS'
        assert all(abs(float(r['raw_ns'])-float(r['frame_p50_ns'])-float(r['corrected_ns']))<.001 for r in rows)
        return dict(samples=len(rows),raw_p50_ns=median(float(r['raw_ns']) for r in rows),
                    frame_p50_ns=median(float(r['frame_p50_ns']) for r in rows),
                    corrected_p50_ns=median(float(r['corrected_ns']) for r in rows),
                    p95_ns=manifest['corrected_p95_ns'])
    rows=list(csv.DictReader((d/"bw.csv").open())); assert len(rows)==1
    r=rows[0]; n=notes(r['notes']); ops=int(r['completed_ops']); active=float(r['seconds'])
    assert int(n['threads'])==c['threads']
    assert n['cpus']=='+'.join(map(str,c['issuer_cpus'])) and int(n['node'])==c['home_node']
    assert ops==int(n['repeat_rounds'])*c['window_bytes']//64
    assert float(n.get('err',0))==0
    if c['holder_cpus']: assert float(n['src_placed_frac'])==1
    if c['phase']!='witness': assert int(n['nt_payload_bytes'])==c['payload_bytes']
    if not c['holder_cpus']: assert int(n['repeat_invalidate'])==1 and float(n['rep_setup_s'])>0
    wall=float(n['rep_wall_s'])
    return dict(rounds=int(n['repeat_rounds']),completed_ops=ops,active_s=active,
                wall_s=wall,setup_s=float(n['rep_setup_s']),
                payload_gbs=ops*c['payload_bytes']/active/1e9,line_gbs=ops*64/active/1e9,
                mops=ops/active/1e6,wall_payload_gbs=ops*c['payload_bytes']/wall/1e9,
                skew=float(n['skew']),notes=n)


def save(path, obj):
    path.write_text(json.dumps(obj,indent=2)+"\n")


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_one(c, out, rounds=50, samples=10240):
    parent=out/c['phase']/case_id(c); parent.mkdir(parents=True,exist_ok=True)
    # Resume only validated calls at the requested (or longer) duration.
    for status in sorted(parent.glob('attempt*/status.json'), reverse=True):
        old=json.loads(status.read_text())
        if old.get('returncode') != 0: continue
        if c['phase'] in ('lat','smoke'):
            if old.get('samples') == samples: return old
        elif old.get('rounds',0) >= rounds and 'active_s' in old:
            return old
    attempt=1
    while (parent/f'attempt{attempt}').exists(): attempt+=1
    d=parent/f'attempt{attempt}'; d.mkdir()
    argv=command(c,d,rounds,samples); save(d/'command.json',dict(c,argv=argv))
    start=time.time()
    with (d/'run.log').open('w') as f:
        p=subprocess.run(argv,stdout=f,stderr=subprocess.STDOUT,timeout=900)
    record=dict(c,source=str(d),attempt=attempt,returncode=p.returncode,
                elapsed_s=time.time()-start)
    save(d/'status.json',record)
    if p.returncode: raise RuntimeError(f"failed {d}: rc={p.returncode}")
    record.update(read_result(c,d)); save(d/'status.json',record)
    print(f"DONE {c['phase']} {case_id(c)} {record.get('active_s',0):.3f}s active "
          f"{record['elapsed_s']:.1f}s wall",flush=True)
    return record


def execute(args, out, manifest):
    pf=PrefetchBracket(arm_all=True)
    manifest['prefetch_before']=pf.read_all()
    def interrupted(signum, frame): raise KeyboardInterrupt(f'signal {signum}')
    signal.signal(signal.SIGTERM,interrupted)
    def uncore():
        values={}
        for cpu in (0,32):
            fd=os.open(f'/dev/cpu/{cpu}/msr',os.O_RDONLY)
            try: values[str(cpu)]=int.from_bytes(os.pread(fd,8,0x620),'little')
            finally: os.close(fd)
        return values
    manifest['uncore_before']=uncore()
    records=manifest.setdefault('records',[])
    def record(r):
        for i,old in enumerate(records):
            if old['source']==r['source']: records[i]=r; break
        else: records.append(r)
        save(out/'manifest.json',manifest)
    try:
        pf.arm()
        manifest['status']='running'; save(out/'manifest.json',manifest)
        for path in PATHS:
            for arm in ARMS: record(run_one(cell('smoke',path,arm,window=64*1024),out,samples=128))
        # Source-witness replay uses the existing retired-load PMU groups.
        for path in ('P1_M','P3_M'):
            for n in (1,16):
                r=run_one(cell('witness',path,'NTWF',n),out)
                r['source_witness']='state_unverified'
                if int(r['notes'].get('core_ncpu',0))==n and float(r['notes'].get('fwd_per_op',0))>=.8:
                    r['source_witness']='dominant_core_forward'
                record(r)
        calibration={}
        planned=manifest['cells']
        for phase in ('lat','sat','extended','fence','residency'):
            work=[c for c in planned if c['phase']==phase]
            random.Random(args.seed).shuffle(work)
            for c in work:
                if phase=='lat': record(run_one(c,out)); continue
                key=(c['path'],c['arm'],c['threads'],c['window_bytes'],c['fence_bytes'])
                if key not in calibration:
                    pilot=run_one(dict(c,phase='pilot'),out)
                    record(pilot)
                    calibration[key]=max(50,math.ceil(50*1.2/pilot['active_s']))
                rounds=calibration[key]
                for attempt in range(3):
                    r=run_one(c,out,rounds); r['duration_ok']=r['active_s']>=1
                    record(r)
                    if r['duration_ok']: break
                    rounds=math.ceil(rounds*1.3/r['active_s']); calibration[key]=rounds
                else: raise RuntimeError(f"duration gate failed: {case_id(c)}")
        # Wider fence cadence is a follow-up only when it changes N=16 BW.
        expanded=[]
        for path in PATHS:
            for arm in ARMS:
                baseline=median(r['payload_gbs'] for r in records if r['phase']=='sat' and
                                r['path']==path and r['arm']==arm and r['threads']==16 and r.get('duration_ok'))
                for fence in (65536,0):
                    candidate=median(r['payload_gbs'] for r in records if r['phase']=='fence' and
                                     r['path']==path and r['arm']==arm and r['fence_bytes']==fence and r.get('duration_ok'))
                    if candidate<=1.05*baseline: continue
                    for n in (1,2,4,8)+(() if path=='P1_M' else (24,32)):
                        for rep in (1,2,3):
                            w=512*MIB if n>16 and path in ('P2_I','P4_I') else 16*MIB
                            expanded.append(cell('fence_followup',path,arm,n,rep,w,fence))
        manifest['fence_followup_cells']=expanded
        for c in expanded:
            key=(c['path'],c['arm'],c['threads'],c['window_bytes'],c['fence_bytes'])
            if key not in calibration:
                p=run_one(dict(c,phase='pilot'),out); record(p)
                calibration[key]=max(50,math.ceil(50*1.2/p['active_s']))
            rounds=calibration[key]
            for _ in range(3):
                r=run_one(c,out,rounds); r['duration_ok']=r['active_s']>=1; record(r)
                if r['duration_ok']: break
                rounds=math.ceil(rounds*1.3/r['active_s'])
            else: raise RuntimeError('followup duration gate')
        # Preserve all measurements; add two reps to unstable groups.
        groups={}
        for r in records:
            if r['phase'] not in ('lat','sat','extended','fence','residency','fence_followup'): continue
            if r['phase']!='lat' and not r.get('duration_ok'): continue
            k=tuple(r[x] for x in ('phase','path','arm','threads','window_bytes','fence_bytes'))
            groups.setdefault(k,[]).append(r)
        for key,group in groups.items():
            metric='corrected_p50_ns' if key[0]=='lat' else 'payload_gbs'
            v=[r[metric] for r in group]
            if (max(v)-min(v))/median(v)<=.1: continue
            c={k:group[0][k] for k in matrix()[0]}
            for rep in (4,5):
                c['rep']=rep
                rounds=group[0].get('rounds',50)
                for _ in range(3):
                    r=run_one(c,out,rounds=rounds)
                    if key[0]!='lat': r['duration_ok']=r['active_s']>=1
                    record(r)
                    if key[0]=='lat' or r['duration_ok']: break
                    rounds=math.ceil(rounds*1.3/r['active_s'])
                else: raise RuntimeError('extra repetition duration gate')
        manifest['status']='complete'
    except BaseException as e:
        manifest['status']='interrupted' if isinstance(e,KeyboardInterrupt) else 'failed'
        manifest['error']=str(e)
        raise
    finally:
        pf.restore()
        manifest['prefetch_restore_mismatches']=pf.verify()
        manifest['uncore_after']=uncore()
        manifest['finished_utc']=time.strftime('%Y-%m-%dT%H:%M:%SZ',time.gmtime())
        save(out/'manifest.json',manifest)


def main():
    ap=argparse.ArgumentParser(); ap.add_argument('--out',required=True)
    ap.add_argument('--dry-run',action='store_true'); ap.add_argument('--seed',type=int,default=20260912)
    ap.add_argument('--resume',action='store_true')
    args=ap.parse_args(); out=Path(args.out).resolve()
    out.mkdir(parents=True,exist_ok=True)
    if (out/'manifest.json').exists() and not args.resume: raise SystemExit('REFUSED: use a new campaign directory or --resume')
    plan=matrix()
    manifest=dict(spec=SPEC,seed=args.seed,dry_run=args.dry_run,cells=plan,status='planned',
                  spec_sha256=sha(ROOT/SPEC),
                  binary_sha256={p:sha(ROOT/'bin'/p) for p in ('host_ntw_probe','bw_run')})
    (out/'topology.txt').write_text(subprocess.check_output(['lscpu','-e=CPU,NODE,SOCKET,CORE'],text=True))
    (out/'source.diff').write_text(subprocess.check_output(['git','diff','--','src/bandwidth','include/bandwidth','src/experiments/host_ntw'],cwd=ROOT,text=True))
    manifest['source_files_sha256']={str(p.relative_to(ROOT)):sha(p) for p in
        [ROOT/'src/experiments/host_ntw/host_ntw_probe.c',Path(__file__).resolve(),ROOT/'src/bandwidth/bw_host.c',ROOT/'src/bandwidth/bw_run.c']}
    manifest['inherited_specs_sha256']={p:sha(ROOT/p) for p in (
        'doc/specs/2026-09-12-path12-host-ntw-bw-lat-ds.zh.md',
        'doc/specs/2026-09-12-path2-partial-write-read-ds.zh.md')}
    if args.resume:
        previous=json.loads((out/'manifest.json').read_text())
        if previous['binary_sha256']!=manifest['binary_sha256'] or previous['spec_sha256']!=manifest['spec_sha256']:
            raise SystemExit('REFUSED: binary/spec changed; new campaign required')
        manifest['records']=previous.get('records',[])
        manifest['resume_history']=previous.get('resume_history',[])+[
            dict(status=previous['status'],error=previous.get('error'),finished_utc=previous.get('finished_utc'))]
    save(out/'manifest.json',manifest)
    if args.dry_run:
        save(out/'commands.json',[dict(c,argv=command(c,out/c['phase']/case_id(c))) for c in plan])
        print(f'{len(plan)} performance cells; dry-run only'); return
    if os.geteuid()!=0: raise SystemExit('run hardware campaign with sudo')
    lockpath=ROOT/'log/gdir_bw_lat/.rig.lock'
    with lockpath.open('a+') as lock:
        print('Waiting for exclusive rig lock',flush=True)
        fcntl.flock(lock,fcntl.LOCK_EX)
        execute(args,out,manifest)


if __name__=='__main__': main()
