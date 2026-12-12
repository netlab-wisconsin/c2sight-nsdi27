#!/usr/bin/env python3
"""plot_single_cha.py — visualise single-line PMON: top1 vs calibrated fixed CHA.

Panels:
  (L) sl_one (top1, per-rep max) and sl_cal (calibrated fixed home CHA) vs the
      batch per-op truth (ref_per_op) for the diagnostic coherence figures. top1
      floors in a flat band ~2; calib hugs y=x.
  (R) median |estimate - truth| per figure for all-CHA sum / top1 / calib: the
      accuracy win (calib closest to the batch per-op count).

Usage: python3 python/experiments/cacheline_latency/plot_single_cha.py <analysis_csv> [--out PNG]
"""
import argparse, csv, statistics
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

FIGS=["snoops_sent_all","dir_update","osb_bcst","sf_s","dir_lookup_snp","hitme_hit"]
REF_FIGS={"dir_lookup_snp","dir_lookup_nosnp","osb_bcst","snoops_sent_all","hitme_hit",
          "snoop_resp_lnd","dir_update","llc_s","llc_m","llc_e","sf_s","sf_e","sf_h",
          "dir_update_ha","dir_update_tor","tor_rrq","tor_ipq"}

def fnum(r,k):
    v=r.get(k,"")
    try: return float(v)
    except (ValueError,TypeError): return None

def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("csv")
    ap.add_argument("--out", default="log/sl_calib_analysis/single_cha_calib.png")
    a=ap.parse_args()
    rows=list(csv.DictReader(open(a.csv)))
    has_cal=any(r.get("sl_cal","")!="" for r in rows)

    fig,(axL,axR)=plt.subplots(1,2,figsize=(15,6))

    # ---- L: top1 + calib vs truth ------------------------------------------
    xt=[]; yt=[]; xc=[]; yc=[]
    for r in rows:
        if r["figure"] not in FIGS: continue
        rp=fnum(r,"ref_per_op")
        if rp is None: continue
        o=fnum(r,"sl_one");  c=fnum(r,"sl_cal")
        if o is not None: xt.append(rp); yt.append(o)
        if c is not None: xc.append(rp); yc.append(c)
    axL.scatter(xt,yt,s=26,alpha=0.45,color="firebrick",label="top1 (per-rep max)")
    if has_cal:
        axL.scatter(xc,yc,s=26,alpha=0.55,color="seagreen",label="calib (fixed home CHA)")
    hi=4.0
    axL.plot([0,hi],[0,hi],"k--",lw=1,label="y=x (estimate = truth)")
    axL.axhspan(0,2.0,color="firebrick",alpha=0.05)
    axL.text(hi*0.62,1.0,"top1 max-of-noise floor ~2",color="firebrick",fontsize=9,ha="center")
    axL.set_xlabel("ref_per_op = batch all-CHA sum / 16384  (per-op truth)")
    axL.set_ylabel("single-line estimate, 1 op")
    axL.set_title("top1 floors on noise; calib tracks the truth\n(diagnostic coherence figures)")
    axL.set_xlim(0,hi); axL.set_ylim(0,8)
    axL.legend(fontsize=8,loc="upper right"); axL.grid(alpha=0.3)

    # ---- R: median |estimate - truth| per figure ---------------------------
    figs=[f for f in REF_FIGS]
    def mae_by_fig(key):
        out={}
        for f in figs:
            es=[]
            for r in rows:
                if r["figure"]!=f: continue
                rp=fnum(r,"ref_per_op"); v=fnum(r,key)
                if rp is None or v is None: continue
                es.append(abs(v-rp))
            if es: out[f]=statistics.median(es)
        return out
    m_all=mae_by_fig("sl_all"); m_top=mae_by_fig("sl_one"); m_cal=mae_by_fig("sl_cal") if has_cal else {}
    order=sorted([f for f in m_top], key=lambda f:m_top[f])
    import numpy as np
    y=np.arange(len(order)); h=0.27
    axR.barh(y+h, [m_all.get(f,0) for f in order], h, color="#bbbbbb", label="all-CHA sum")
    axR.barh(y,    [m_top.get(f,0) for f in order], h, color="firebrick", label="top1")
    if has_cal:
        axR.barh(y-h,[m_cal.get(f,0) for f in order], h, color="seagreen", label="calib")
    axR.set_yticks(y); axR.set_yticklabels(order,fontsize=8)
    axR.set_xlabel("median |estimate - batch per-op truth|  (lower = more accurate)")
    axR.set_title("Accuracy vs the batch truth, per figure\n(calib closest)")
    axR.set_xlim(0,8); axR.legend(fontsize=8,loc="lower right"); axR.grid(axis="x",alpha=0.3)

    fig.suptitle("Single-line PMON: calibrated fixed home CHA (--pmon-cha-calib) "
                 "removes the top1 bias floor and tracks the per-op truth",fontsize=12)
    fig.tight_layout(rect=[0,0,1,0.96])
    fig.savefig(a.out,dpi=130)
    print(f"[written] {a.out}")

if __name__=="__main__":
    main()
