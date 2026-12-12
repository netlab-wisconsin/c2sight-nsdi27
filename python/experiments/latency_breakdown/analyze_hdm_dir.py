#!/usr/bin/env python3
"""analyze_hdm_dir — does the device DCOH read/write a SEPARATE directory
address on the HDM DRAM bus, or is the directory inline (ECC, same address)?

Input: a dir-scan run base (e.g. log/events_verify/<date>_hdm_dir/) holding one
subdir per corner, each with a coh trace CSV (trace_*.csv) and run.log carrying
"test_line_addr=0x..".

Method (device ops only — they are bracketed by TGEN issue->complete, so a beat
in that window is caused by THAT op):
  - For each device op, list HDM beats in [issue_ts, complete_ts+slack].
  - Classify each beat addr: DATA = inside the test page [base, base+64 lines);
    OTHER = anything else (a candidate separate directory location).
  - A real separate-dir access is TIME-CORRELATED with the op; compare the
    in-window OTHER count to the ambient background rate to rule out noise.

Verdict per corner:
  - in-window beats are only DATA  -> directory is NOT a separate DRAM address
    (inline ECC with the data line, or on-chip DCOH SRAM — indistinguishable on
    the bus; either way: zero separate DRAM access).
  - in-window OTHER >> background    -> separate directory region; report offset.
Also reports the AW-on-READ fingerprint (a write riding a read = dir write-back).
"""
import csv, glob, os, sys, bisect

def load(trace):
    rows=[]
    with open(trace) as f:
        rd=csv.reader(f); next(rd,None)
        for r in rd:
            if len(r)<8: continue
            rows.append((int(r[0]), r[2], r[3], r[4], int(r[5],16), r[6]))
    return rows  # (ts, source, sub, dir, addr, detail)

def page_base(corner_dir):
    for ln in open(os.path.join(corner_dir,"run.log")):
        if "test_line_addr=0x" in ln:
            return int("0x"+ln.split("test_line_addr=0x")[1].split()[0],16)
    return None

def analyze(corner_dir, slack=64):
    traces=glob.glob(os.path.join(corner_dir,"trace_*.csv"))
    if not traces: return None
    rows=load(traces[0]); base=page_base(corner_dir)
    if base is None: return None
    hdm=[r for r in rows if r[1]=="HDM"]; hts=[h[0] for h in hdm]
    issues=[r for r in rows if r[1]=="TGEN" and "issue" in r[5]]
    comps =[r for r in rows if r[1]=="TGEN" and "complete" in r[5]]
    span = (rows[-1][0]-rows[0][0]) if rows else 1
    # op windows (measurement phase = use all device ops)
    win=[]; wtot=0
    for iss in issues:
        comp=next((c for c in comps if c[0]>=iss[0]), None)
        if not comp: continue
        a,b=iss[0],comp[0]+slack; win.append((a,b,iss[4],iss[4],iss)); wtot+=(b-a)
    def inwin(a,b):
        lo=bisect.bisect_left(hts,a); hi=bisect.bisect_right(hts,b); return hdm[lo:hi]
    data_ar=data_aw=oth_ar=oth_aw=0; others=[]
    for (a,b,_d,_e,iss) in win:
        for h in inwin(a,b):
            ph=h[5].split()[0]; isdata=base<=h[4]<base+64
            if   ph=="AR" and isdata: data_ar+=1
            elif ph=="AW" and isdata: data_aw+=1
            elif ph=="AR": oth_ar+=1; others.append(h[4]-iss[4])
            elif ph=="AW": oth_aw+=1; others.append(h[4]-iss[4])
    # ambient background: HDM beats OUTSIDE all op windows, per-cycle, scaled to wtot
    outside=len(hdm)-(data_ar+data_aw+oth_ar+oth_aw)
    out_span=max(1,span-wtot)
    exp_bg=outside*(wtot/out_span)
    return dict(corner=os.path.basename(corner_dir), base=base, ops=len(win),
                hdm_total=len(hdm), data_ar=data_ar, data_aw=data_aw,
                oth_ar=oth_ar, oth_aw=oth_aw, exp_bg=exp_bg,
                others=sorted(set(others)))

def main():
    runbase=sys.argv[1]
    dirs=sorted(d for d in glob.glob(os.path.join(runbase,"*")) if os.path.isdir(d))
    print(f"{'corner':22} {'ops':>4} {'DATA_AR':>7} {'DATA_AW':>7} "
          f"{'OTH_AR':>6} {'OTH_AW':>6} {'~bg_inwin':>9}  verdict")
    print("-"*92)
    for d in dirs:
        r=analyze(d)
        if not r: continue
        oth=r['oth_ar']+r['oth_aw']
        if oth==0:
            v="inline/on-chip (no separate DRAM dir addr)"
        elif oth > 3*r['exp_bg']:
            v=f"SEPARATE dir? offsets={[hex(o) for o in r['others'][:4]]}"
        else:
            v=f"OTHER={oth} ~= background ({r['exp_bg']:.1f}) -> noise, not dir"
        print(f"{r['corner']:22} {r['ops']:>4} {r['data_ar']:>7} {r['data_aw']:>7} "
              f"{r['oth_ar']:>6} {r['oth_aw']:>6} {r['exp_bg']:>9.1f}  {v}")

if __name__=="__main__":
    main()
