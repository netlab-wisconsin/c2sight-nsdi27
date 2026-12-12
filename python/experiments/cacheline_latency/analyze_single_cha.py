#!/usr/bin/env python3
"""analyze_single_cha.py — does single-line (single-home-CHA) PMON work?

Compares, per corner per figure, three numbers:
  sl_all  = single-line run, all-CHA SUM (both sockets), net WORK-IDLE, 1 op
  sl_one  = single-line run, single hottest home-CHA, net WORK-IDLE, 1 op
  ref_pop = reference BATCH run, all-CHA SUM / replay_samples  (per-op truth)

Two comparisons:
  WITHIN the single-line run (apples-to-apples, identical 1-op workload):
    - 更好 (better?):   std_ratio = std(sl_all) / std(sl_one)   [from the .rpt]
    - 丢东西 (loss?):   is sl_one ~= sl_all, or much smaller? classify the
                        excess as NOISE-removed (good) vs SPREAD-lost (bad)
                        using sl_all relative-std.
  ACROSS to the reference batch (does single-line reproduce the per-op truth):
    - 行不行 (works?):  sl_one vs ref_pop per figure per corner.

Usage:
  python3 python/experiments/cacheline_latency/analyze_single_cha.py <single_line_run_dir> <reference_dir> [--out DIR]
"""
import argparse, csv, math, os, re, statistics, sys

# noise-check figure line:
#   snoops_sent_all   23.1 s37.99[4,145]   S1C12 2.0 s0.66[1,3]   57.78
FIG_RE = re.compile(
    r'^\s+(\S+)\s+'
    r'([\d.]+)\s+s([\d.]+)\[(\d+),(\d+)\]\s+'          # sum_all: mean std min max
    r'S(\d)C(-?\d+)\s+([\d.]+)\s+s([\d.]+)\[(\d+),(\d+)\]\s+'  # top1: sock cha mean std min max
    r'([\d.]+)\s*$')                                    # std_ratio
# calibrated variant (--pmon-cha-calib): extra fixed-home-CHA group + ratio_calib
FIG_RE_CAL = re.compile(
    r'^\s+(\S+)\s+'
    r'([\d.]+)\s+s([\d.]+)\[(\d+),(\d+)\]\s+'          # sum_all
    r'S(\d)C(-?\d+)\s+([\d.]+)\s+s([\d.]+)\[(\d+),(\d+)\]\s+'  # top1
    r'S(\d)C(-?\d+)\s+([\d.]+)\s+s([\d.]+)\[(\d+),(\d+)\]\s+'  # calib (fixed home)
    r'([\d.]+)\s+([\d.]+)\s*$')                         # ratio_top1 ratio_calib
CASE_RE  = re.compile(r'^case:\s*(\S+)')
CALSRC_RE= re.compile(r'calibrated home CHA \[([^\]]+)\]:\s*S(\d)C(-?\d+)')
TIMED_RE = re.compile(r'^timed:\s.*median_ns=([\d.]+)')
HOME_RE  = re.compile(r'home CHA \(snoops_sent_all spike\):\s*S(\d)\s*CHA(-?\d+)\s*=\s*([\d.]+)')

# coherence event figures (per-op counts; a single line homes on ONE CHA, so the
# home CHA should hold the whole signal). occupancy/clock figures are inherently
# spread across CHAs -> excluded from the loss verdict.
OCC_FIGS = {"tor_occ_drd","tor_clk_ia","tor_occ_rrq","tor_clk_rrq",
            "tor_occ_prq","tor_clk_prq",
            # PASS_P/Q/R (2026-09-03, breakdown_tor_residency)
            "tor_occ_rrq_any","tor_clk_rrqa",
            "tor_occ_ia_any","tor_clk_iaa",
            "tor_occ_ipq","tor_clk_ipq"}
# figures the reference batch (8-pass) also has -> usable for the cross-ref check
REF_FIGS = {"dir_lookup_snp","dir_lookup_nosnp","osb_bcst","snoops_sent_all",
            "hitme_hit","snoop_resp_lnd","dir_update","llc_s","llc_m","llc_e",
            "sf_s","sf_e","sf_h","dir_update_ha","dir_update_tor",
            "tor_ia_hit","tor_ia_miss","tor_ia_miss_drd","tor_ia_miss_rfo",
            "tor_io","tor_rrq","tor_ipq","tor_all"}

def parse_rpt(path):
    """-> (case, median_ns, {fig: dict}, home_cha, calib_src)"""
    case=None; med=None; figs={}; home=None; calsrc=None
    with open(path) as f:
        for ln in f:
            m=CASE_RE.match(ln)
            if m: case=m.group(1); continue
            m=TIMED_RE.match(ln)
            if m and med is None: med=float(m.group(1)); continue
            m=CALSRC_RE.search(ln)
            if m: calsrc=m.group(1); continue
            m=HOME_RE.search(ln)
            if m: home=(f"S{m.group(1)}C{m.group(2)}", float(m.group(3))); continue
            m=FIG_RE_CAL.match(ln)
            if m:
                fig=m.group(1)
                figs[fig]=dict(
                    sl_all=float(m.group(2)), sl_all_sd=float(m.group(3)),
                    top_sock=int(m.group(6)), top_cha=int(m.group(7)),
                    sl_one=float(m.group(8)), sl_one_sd=float(m.group(9)),
                    cal_sock=int(m.group(12)), cal_cha=int(m.group(13)),
                    sl_cal=float(m.group(14)), sl_cal_sd=float(m.group(15)),
                    std_ratio=float(m.group(18)), std_ratio_cal=float(m.group(19)))
                continue
            m=FIG_RE.match(ln)
            if m:
                fig=m.group(1)
                figs[fig]=dict(
                    sl_all=float(m.group(2)), sl_all_sd=float(m.group(3)),
                    sl_all_mn=float(m.group(4)), sl_all_mx=float(m.group(5)),
                    top_sock=int(m.group(6)), top_cha=int(m.group(7)),
                    sl_one=float(m.group(8)), sl_one_sd=float(m.group(9)),
                    sl_one_mn=float(m.group(10)), sl_one_mx=float(m.group(11)),
                    std_ratio=float(m.group(12)),
                    sl_cal=None, sl_cal_sd=None, cal_cha=None, std_ratio_cal=None)
    return case, med, figs, home, calsrc

def parse_ref(ref_dir):
    """reference pmon_summary.csv -> {case: {fig: per_op_float}}, replay_samples"""
    path=os.path.join(ref_dir,"pmon_summary.csv")
    out={}; n=None
    rows=list(csv.DictReader(open(path)))
    for r in rows:
        case=r["case"]
        try: n=int(r["replay_samples"])
        except (KeyError,ValueError,TypeError): n=16384
        d={}
        for fig in REF_FIGS:
            v=r.get(fig)
            if v is None: continue
            mm=re.match(r'([\d.\-]+)',v.strip())
            if mm: d[fig]=float(mm.group(1))/max(n,1)
        out[case]=d
    return out, n

def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("single_line_dir")
    ap.add_argument("reference_dir")
    ap.add_argument("--out", default=None)
    a=ap.parse_args()
    raw=os.path.join(a.single_line_dir,"raw")
    out=a.out or os.path.join(a.single_line_dir,"analysis")
    os.makedirs(out, exist_ok=True)

    ref, nref = parse_ref(a.reference_dir)

    # ---- parse every single-line corner ------------------------------------
    rows=[]   # flat (corner,figure,...) records
    corners={}
    for cn in sorted(os.listdir(raw)):
        rpt=os.path.join(raw,cn,"result.rpt")
        if not os.path.isfile(rpt): continue
        case,med,figs,home,calsrc=parse_rpt(rpt)
        if case is None: continue
        # key on the DIRECTORY name, not the internal 'case:' line: device-op
        # corners drop their cache-hint suffix internally (CXL_R-shared ->
        # 'case: ...CXL_R'), which would collide hint variants and break the
        # match to the reference's hint-suffixed keys.
        case=cn
        corners[case]=dict(median=med, home=home, figs=figs, calsrc=calsrc)
        for fig,d in figs.items():
            rp=ref.get(case,{}).get(fig)
            cal=d.get("sl_cal")
            rows.append(dict(corner=case, figure=fig, median_ns=med,
                             sl_all=d["sl_all"], sl_all_sd=d["sl_all_sd"],
                             sl_one=d["sl_one"], sl_one_sd=d["sl_one_sd"],
                             sl_cal=("" if cal is None else cal),
                             sl_cal_sd=("" if d.get("sl_cal_sd") is None else d["sl_cal_sd"]),
                             std_ratio_cal=("" if d.get("std_ratio_cal") is None else d["std_ratio_cal"]),
                             top_cha=f"S{d['top_sock']}C{d['top_cha']}",
                             cal_cha=("" if d.get("cal_cha") is None else f"S{d['cal_sock']}C{d['cal_cha']}"),
                             std_ratio=d["std_ratio"],
                             ref_per_op=("" if rp is None else round(rp,4))))

    # ---- write the flat comparison CSV -------------------------------------
    csvp=os.path.join(out,"single_cha_vs_all_cha.csv")
    cols=["corner","figure","median_ns","sl_all","sl_all_sd","sl_one","sl_one_sd",
          "sl_cal","sl_cal_sd","std_ratio","std_ratio_cal","top_cha","cal_cha","ref_per_op"]
    with open(csvp,"w",newline="") as f:
        w=csv.DictWriter(f,fieldnames=cols); w.writeheader()
        for r in rows: w.writerow(r)

    # ---- aggregate verdicts -------------------------------------------------
    def q(xs,p):
        xs=sorted(xs)
        if not xs: return float('nan')
        k=(len(xs)-1)*p; lo=int(math.floor(k)); hi=int(math.ceil(k))
        return xs[lo] if lo==hi else xs[lo]+(xs[hi]-xs[lo])*(k-lo)

    # signal mask: figures with a real per-op count (sl_all mean >= 1 so the
    # std_ratio is meaningful, and not an occupancy figure)
    sig=[r for r in rows if r["figure"] not in OCC_FIGS and r["sl_all"]>=1.0]

    lines=[]
    P=lines.append
    P("# Single-line (single-home-CHA) PMON — does it work, lose anything, do better?\n")
    P(f"single-line run : {a.single_line_dir}  (tests=1 iters=1, 1 op/window)")
    P(f"reference batch : {a.reference_dir}  (replay_samples={nref}/window, all-CHA sum)")
    P(f"corners parsed  : {len(corners)}   (corner,figure) signal records: {len(sig)}\n")
    P("CAVEAT on ref_per_op: single-line measures ONE cold op; the batch averages")
    P("replay_samples re-touching scan ops, so its per-op count can be diluted below")
    P("the true cold-op value. The floor finding does NOT rely on it — the resolution")
    P("test (a local-Invalid read that physically cannot snoop, yet reads sl_one~2) is")
    P("confound-free. The batch all-CHA SUM /N is still the most ambient-free per-op")
    P("number of the three (dividing by N averages the per-window ambient away).\n")

    # 更好 — noise reduction (variance only; see bias section before trusting it)
    srs=[r["std_ratio"] for r in sig if r["std_ratio"]>0]
    P("## 更好 (better?) — VARIANCE reduction  std_ratio = std(all-CHA sum) / std(single home CHA)")
    P(f"  over {len(srs)} signal (corner,figure) records:")
    P(f"    median std_ratio = {statistics.median(srs):.1f}x   "
      f"p25={q(srs,.25):.1f}x  p75={q(srs,.75):.1f}x  max={max(srs):.0f}x")
    frac=sum(1 for x in srs if x>=2)/len(srs)
    P(f"    {100*frac:.0f}% of records have >=2x less run-to-run VARIANCE from reading one CHA")
    P("  CAUTION: lower variance is partly real (1 CHA omits 33 noisy CHAs) and partly")
    P("  floor-saturation (top1 pins near a max-of-noise floor, which is itself stable).")
    P("  Read the BIAS section next — low variance does not imply an accurate count.\n")
    # per-figure median std_ratio (coherence figures)
    byfig={}
    for r in sig: byfig.setdefault(r["figure"],[]).append(r["std_ratio"])
    P("  per-figure median std_ratio (coherence figures, sorted):")
    for fig,xs in sorted(byfig.items(), key=lambda kv:-statistics.median(kv[1])):
        P(f"    {fig:22s} {statistics.median(xs):6.1f}x   (n={len(xs)})")
    P("")

    # 丢东西 / BIAS — the max-of-noise floor of the top1 proxy
    P("## 丢东西 (loss / bias?) — the top1 proxy has a max-of-noise FLOOR")
    P("  top1 = the hottest CHA *per rep*. When the per-op signal is weak, the")
    P("  hottest of 34 CHAs is just the noisiest CHA -> a positive bias floor that")
    P("  does NOT depend on the true count. Detect it: the minimum sl_one a figure")
    P("  ever reaches across all corners is its noise floor; compare to the largest")
    P("  per-op truth (ref_per_op) the reference ever shows for that figure.")
    P("  floor = p10 of sl_one over corners (the bias). unresolvable% = corners whose")
    P("  true per-op count (ref_per_op) is below that floor -> single-line cannot see")
    P("  them above the bias. (ref_per_op may be cold/warm-diluted; treat as a guide.)")
    P(f"  {'figure':18s} {'floor(p10)':>10s} {'med sl_one':>10s} {'unresolvable%':>13s}")
    tot_unres=[]
    for fig in sorted(byfig):
        ones=sorted(r["sl_one"] for r in rows if r["figure"]==fig)
        refs=[float(r["ref_per_op"]) for r in rows if r["figure"]==fig and r["ref_per_op"]!=""]
        if not ones: continue
        floor=ones[max(0,int(0.10*(len(ones)-1)))]; med=statistics.median(ones)
        if refs:
            unres=100.0*sum(1 for x in refs if x<floor)/len(refs)
            tot_unres.append(unres)
        else:
            unres=float('nan')
        P(f"  {fig:18s} {floor:10.2f} {med:10.2f} {unres:12.0f}%")
    if tot_unres:
        P(f"\n  => across coherence figures, a median of {statistics.median(tot_unres):.0f}% of corners have a")
        P(f"     true per-op count below the single-CHA bias floor — i.e. they cannot be")
        P(f"     resolved at 1 op with the current top1 proxy.")
    P("")

    # does single-CHA DISTINGUISH a should-fire from a should-not-fire corner?
    P("## resolution test — can single-CHA tell a snooping corner from a non-snooping one?")
    def get(c,f,k):
        r=next((x for x in rows if x["corner"]==c and x["figure"]==f),None)
        return r[k] if r else None
    probe=[("S0.S0_I.S0_R","local-I read: must NOT snoop"),
           ("S1.CXL_S.S0_R","device-S remote read: SHOULD snoop"),
           ("S1.CXL_M.S0_R","device-M remote read: SHOULD snoop"),
           ("S0.S0_E.S1_R","xsocket-E read: SHOULD snoop")]
    P(f"  {'corner':16s} {'sl_all':>8s} {'sl_one':>8s} {'ref/op':>8s}   expectation")
    for c,desc in probe:
        a_=get(c,'snoops_sent_all','sl_all'); o_=get(c,'snoops_sent_all','sl_one'); rp=get(c,'snoops_sent_all','ref_per_op')
        if o_ is not None:
            P(f"  {c:16s} {a_:>8.1f} {o_:>8.1f} {str(rp):>8s}   {desc}")
    P("  if the should-NOT and SHOULD rows share the same sl_one, the proxy is floored.")
    P("")

    # 行不行 — cross-ref to per-op truth, split by signal strength
    P("## 行不行 (works?) — single home CHA (sl_one) vs reference per-op truth, by strength")
    def rankcorr(pairs):
        if len(pairs)<3: return float('nan')
        xs=[p[0] for p in pairs]; ys=[p[1] for p in pairs]
        def rank(v):
            order=sorted(range(len(v)), key=lambda i:v[i]); rk=[0]*len(v)
            for i,o in enumerate(order): rk[o]=i
            return rk
        rx,ry=rank(xs),rank(ys); mx=statistics.mean(rx); my=statistics.mean(ry)
        num=sum((rx[i]-mx)*(ry[i]-my) for i in range(len(rx)))
        den=math.sqrt(sum((v-mx)**2 for v in rx)*sum((v-my)**2 for v in ry)) or 1
        return num/den
    allp=[(r["sl_one"],float(r["ref_per_op"])) for r in rows
          if r["figure"] in REF_FIGS and r["figure"] not in OCC_FIGS and r["ref_per_op"]!=""]
    strong=[(r["sl_one"],float(r["ref_per_op"])) for r in rows
            if r["figure"] in REF_FIGS and r["figure"] not in OCC_FIGS
            and r["ref_per_op"]!="" and float(r["ref_per_op"])>=0.5]
    P(f"  rank correlation top1 (sl_one) vs ref_per_op:")
    P(f"    all signal records (n={len(allp)})              : {rankcorr(allp):.3f}")
    P(f"    strong-signal only (ref_per_op>=0.5, n={len(strong)}) : {rankcorr(strong):.3f}")
    P("    (low overall corr = floored on weak corners; higher when restricted to strong)")

    # calibrated fixed-CHA comparison (only if the run had --pmon-cha-calib)
    has_cal=any(r["sl_cal"]!="" for r in rows)
    if has_cal:
        P("\n## CALIB (--pmon-cha-calib) — fixed home CHA vs top1, vs per-op truth")
        srcs={}
        for cn,d in corners.items(): srcs[d.get("calsrc") or "?"]=srcs.get(d.get("calsrc") or "?",0)+1
        P("  home-CHA calibration source (per corner): "
          + ", ".join(f"{k}={v}" for k,v in sorted(srcs.items(),key=lambda kv:-kv[1])))
        calp=[(float(r["sl_cal"]),float(r["ref_per_op"])) for r in rows
              if r["figure"] in REF_FIGS and r["figure"] not in OCC_FIGS
              and r["ref_per_op"]!="" and r["sl_cal"]!=""]
        cstrong=[(float(r["sl_cal"]),float(r["ref_per_op"])) for r in rows
                 if r["figure"] in REF_FIGS and r["figure"] not in OCC_FIGS
                 and r["ref_per_op"]!="" and r["sl_cal"]!="" and float(r["ref_per_op"])>=0.5]
        P(f"  rank correlation calib (sl_cal) vs ref_per_op:")
        P(f"    all signal records (n={len(calp)})              : {rankcorr(calp):.3f}   (top1 was {rankcorr(allp):.3f})")
        P(f"    strong-signal only (n={len(cstrong)})             : {rankcorr(cstrong):.3f}   (top1 was {rankcorr(strong):.3f})")
        # accuracy: |estimate - truth| for calib vs top1 vs all-CHA-sum
        def mae(key,xform=lambda v:v):
            es=[]
            for r in rows:
                if r["figure"] not in REF_FIGS or r["figure"] in OCC_FIGS: continue
                if r["ref_per_op"]=="" or r.get(key) in ("",None): continue
                es.append(abs(xform(float(r[key]))-float(r["ref_per_op"])))
            return statistics.median(es) if es else float('nan')
        P(f"  median |estimate - ref_per_op| (closeness to the batch per-op truth):")
        P(f"    all-CHA sum : {mae('sl_all'):.2f}")
        P(f"    top1        : {mae('sl_one'):.2f}")
        P(f"    calib       : {mae('sl_cal'):.2f}   (lower = closer to truth)")
        # resolution test with calib
        P("  resolution (snoops_sent_all): does calib separate snoop vs no-snoop?")
        for c,desc in [("S0.S0_I.S0_R","local-I"),("S1.CXL_S.S0_R","device-S"),
                       ("S1.CXL_M.S0_R","device-M"),("S0.S0_E.S1_R","xsock-E")]:
            r=next((x for x in rows if x["corner"]==c and x["figure"]=="snoops_sent_all"),None)
            if r: P(f"    {c:16s} top1={str(r['sl_one']):>5s} calib={str(r['sl_cal']):>5s} ref={str(r['ref_per_op']):>7s}  {desc}")
        # noise floor: lowest calib vs lowest top1 for snoops
        sn_top=[r["sl_one"] for r in rows if r["figure"]=="snoops_sent_all"]
        sn_cal=[float(r["sl_cal"]) for r in rows if r["figure"]=="snoops_sent_all" and r["sl_cal"]!=""]
        if sn_cal:
            P(f"  snoops_sent_all noise floor (min over corners): top1={min(sn_top):.2f}  calib={min(sn_cal):.2f}")
    P("\n  see single_cha_vs_all_cha.csv for the full per-corner table.")

    rep=os.path.join(out,"single_cha_report.md")
    open(rep,"w").write("\n".join(lines)+"\n")
    print("\n".join(lines))
    print(f"\n[written] {csvp}\n[written] {rep}")

if __name__=="__main__":
    main()
