#!/usr/bin/env python3
"""merge_bucket_chart.py — rebuild ALL chart_<state>_<op>.{csv,md} from a CHA-bucket run.

Six columns per chart, including the S_R corner:
  | corner | median_ns | new_s0 (p25>0.8) | new_s1 (p25>0.8) | old_s0 | old_s1 |
new = bucket home-CHA[k] per-op ([p25,p75]-trimmed mean, p25>NEW_P25);
old = batch all-CHA per-op (min>OLD_KEEP).  Old data + median + counters from the
existing chart CSV. Usage: merge_bucket_chart.py <bucket_run_dir> <results_dir>
"""
import csv, os, re, sys, glob

NEW_P25=0.8; OLD_KEEP=0.6
CAL=re.compile(r'^\s+(\S+)\s+[\d.]+\s+s[\d.]+\[\d+,\d+\]\s+S\d+C-?\d+\s+[\d.]+\s+s[\d.]+\[\d+,\d+\]\s+'
               r'C(-?\d+)\s+([\d.]+)\s+s[\d.]+\[([\d.]+),([\d.]+)\]\s+'
               r'C(-?\d+)\s+([\d.]+)\s+s[\d.]+\[([\d.]+),([\d.]+)\]\s+[\d.]+\s+[\d.]+\s*$')
BANNER=re.compile(r'calibrated home CHA index \[[^\]]+\]:\s*C(-?\d+)\s+\(home socket S(\d)')
CELL=re.compile(r'([\d.]+)\[([\d.\-]+),([\d.\-]+)\]')

def parse_new(rpt):
    home=None; figs={}
    for ln in open(rpt):
        m=BANNER.search(ln)
        if m: home=(int(m.group(1)),int(m.group(2))); continue
        m=CAL.match(ln)
        if m: figs[m.group(1)]=((float(m.group(3)),float(m.group(4)),float(m.group(5))),
                                (float(m.group(7)),float(m.group(8)),float(m.group(9))))
    return home,figs

def parse_cell(s):
    m=CELL.match(s.strip()) if s else None
    return (float(m.group(1)),float(m.group(2)),float(m.group(3))) if m else None

def display_corner(name):
    # I (Invalid) start_state fixes start_node=S0, so the middle 'S0_I' is
    # redundant for I_R/I_W: 'S1.S0_I.CXL_R-nc' -> 'S1.CXL_R-nc'. Idempotent;
    # E/S/M and 2-segment names pass through unchanged.
    p=name.split(".")
    return f"{p[0]}.{p[2]}" if len(p)==3 and p[1].rsplit("_",1)[-1]=="I" else name

def main(argv):
    run,res=argv[1],argv[2]
    raw=os.path.join(run,"raw"); chart=os.path.join(res,"chart")
    newd={}
    for cn in os.listdir(raw):
        rpt=os.path.join(raw,cn,"result.rpt")
        if os.path.isfile(rpt): newd[display_corner(cn)]=parse_new(rpt)
    for path in sorted(glob.glob(os.path.join(chart,"chart_*_[RW].csv"))):
        mt=re.match(r"chart_(\w+)_([RW])",os.path.basename(path)); state,op=mt.group(1),mt.group(2)
        with open(path) as f:
            rd=csv.reader(f); hdr=next(rd); rows=[r for r in rd]
        ci={h:i for i,h in enumerate(hdr)}
        base=[h for h in hdr if (h+"_s0") in ci and not h.startswith("new_")
              and h not in ("corner","median_ns","replay_samples","new_home_cha")]
        new_cols=["new_home_cha"]+[f"new_s0_{b}" for b in base]+[f"new_s1_{b}" for b in base]
        old_cols=[h for h in hdr if h not in ("corner","median_ns") and not h.startswith("new_")]
        with open(path,"w",newline="") as f:
            w=csv.writer(f); w.writerow(["corner","median_ns"]+new_cols+old_cols)
            for r in rows:
                corner=display_corner(r[ci["corner"]]); med=r[ci["median_ns"]]
                home,figs=newd.get(corner,(None,{}))
                hc=(f"S{home[1]}C{home[0]}" if home else "")
                def cl(sock,b):
                    v=figs.get(b);
                    return f"{v[sock][0]:.3f}[{v[sock][1]:.3f},{v[sock][2]:.3f}]" if v else ""
                w.writerow([corner,med,hc]+[cl(0,b) for b in base]+[cl(1,b) for b in base]
                           +[r[ci[h]] for h in old_cols])
        L=[f"### `*.*_{state}.*_{op}` — NEW = CHA-bucket home-CHA[k] per-op on each socket "
           f"([p25,p75]-trimmed mean; clean = p25>{NEW_P25}); OLD = batch all-CHA per-op "
           f"(min>{OLD_KEEP}); median_ns = robust 16384-op median","",
           f"| corner | median_ns | new_s0 (p25>{NEW_P25}) | new_s1 (p25>{NEW_P25}) | old_s0 (min>{OLD_KEEP}) | old_s1 |",
           "|---|---:|---|---|---|---|"]
        for r in rows:
            corner=display_corner(r[ci["corner"]]); med=r[ci["median_ns"]]
            home,figs=newd.get(corner,(None,{})); hc=(f"C{home[0]}" if home else "")
            def nc(sock):
                out=[f"{b}({figs[b][sock][0]:.2f}[{figs[b][sock][1]:.1f},{figs[b][sock][2]:.1f}])"
                     for b in base if figs.get(b) and figs[b][sock][1]>NEW_P25]
                return (f"[{hc}] " if hc and out else "")+" ".join(out)
            def oc(suf):
                out=[]
                for b in base:
                    if b+suf not in ci: continue
                    mmm=parse_cell(r[ci[b+suf]])
                    if mmm and mmm[1]>OLD_KEEP: out.append(f"{b}({mmm[0]:.2f}[{mmm[1]:.2f},{mmm[2]:.2f}])")
                return " ".join(out)
            L.append(f"| {corner} | {med} | {nc(0)} | {nc(1)} | {oc('_s0')} | {oc('_s1')} |")
        open(path[:-4]+"_brief.md","w").write("\n".join(L)+"\n")
        print(f"updated {os.path.basename(path)[:-4]}  rows={len(rows)}")

if __name__=="__main__": main(sys.argv)
