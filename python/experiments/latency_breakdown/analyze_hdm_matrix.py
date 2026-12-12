#!/usr/bin/env python3
"""analyze_hdm_matrix — HDM DRAM access pattern per corner, for host AND device
ops. Unlike analyze_hdm_dir (TGEN-window based, device-only), this is
ADDRESS-based: on-page = HDM beat addr in the freshly-allocated test page
[base, base+64 lines); background never touches our page. Splits control vs
measurement by the largest time gap (clst_phase sleeps ~200ms before the
measurement replay; measurement ops are a tight cluster).
"""
import csv, glob, os, sys

GAP = 8_000_000   # cycles (~20ms) — boundary between control and measurement clusters

def load(t):
    out=[]
    with open(t) as f:
        rd=csv.reader(f); next(rd,None)
        for r in rd:
            if len(r)<8: continue
            out.append((int(r[0]), r[2], int(r[5],16), r[6]))
    return out

def base_of(d):
    for ln in open(os.path.join(d,"run.log")):
        if "test_line_addr=0x" in ln:
            return int("0x"+ln.split("test_line_addr=0x")[1].split()[0],16)

def measurement_cluster(rows):
    """beats after the last gap>GAP = the measurement replay."""
    if not rows: return rows
    ts=[r[0] for r in rows]
    cut=0
    for i in range(1,len(rows)):
        if ts[i]-ts[i-1] > GAP: cut=i
    return rows[cut:]

def analyze(d):
    tr=glob.glob(os.path.join(d,"trace_*.csv"))
    if not tr: return None
    rows=load(tr[0]); base=base_of(d)
    onpage=[r for r in rows if base<=r[2]<base+64]
    meas=measurement_cluster(onpage)
    def tally(rs):
        ar=sum(1 for r in rs if r[1]=="HDM" and r[3].startswith("AR"))
        aw=sum(1 for r in rs if r[1]=="HDM" and r[3].startswith("AW"))
        return ar,aw
    car,caw=tally([r for r in onpage if r not in meas])
    mar,maw=tally(meas)
    # per-line phase set in measurement
    lines={}
    for r in meas:
        if r[1]=="HDM":
            off=(r[2]-base); lines.setdefault(off,[]).append(r[3].split()[0])
    return dict(corner=os.path.basename(d), base=base,
                ctrl_ar=car, ctrl_aw=caw, meas_ar=mar, meas_aw=maw,
                lines=lines, meas=meas, onpage=len(onpage))

def main():
    rb=sys.argv[1]
    order=["i_s0_r","i_s0_w","i_s1_r","i_s1_w","i_cxl_r","i_cxl_w",
           "s0s_s1_r","s0s_s1_w","s0s_s0_r","s0s_s0_w"]
    dirs={os.path.basename(d):d for d in glob.glob(os.path.join(rb,"*")) if os.path.isdir(d)}
    print(f"{'corner':10} {'rendered':18} | measurement on-page DRAM | interpretation")
    print(f"{'':10} {'':18} | {'AR':>3} {'AW':>3}  per-line(off:phases)")
    print("-"*100)
    for k in order:
        if k not in dirs: continue
        r=analyze(dirs[k]);  rl=None
        # rendered name
        rn=""
        for ln in open(os.path.join(dirs[k],"run.log")):
            if ln.startswith("TRACE case="): rn=ln.split("case=")[1].split()[0]; break
        pl=" ".join(f"+{off//1:#x}:{','.join(ph)}" for off,ph in sorted(r['lines'].items()))
        print(f"{k:10} {rn:18} | {r['meas_ar']:>3} {r['meas_aw']:>3}  {pl}")
    print()
    print("(off is the byte offset from page base; AR=DRAM read, AW=DRAM write.")
    print(" AW on a READ op = directory/data write-back fingerprint.)")

if __name__=="__main__": main()
