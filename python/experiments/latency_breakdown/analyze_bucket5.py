#!/usr/bin/env python3
"""Bucket 5 — snoop issue & response-class matrix: compute per-event verdicts.

Reads the four run dirs produced under log/events_verify/<date>_bucket5/ and
emits analysis.md + event_status.csv. Latency deltas (rule-1 corner subtraction)
carry the verdicts; per-op PMON counts (raw/replay_samples) are noisy at 1 op and
used only as qualitative corroboration (see [[project_single_cha_noise_validated]]).

Frames: host corners = TSC ns; device (op_node=CXL) = FPGA ns. Never subtract across.
"""
import csv, os, re, sys, glob

BASE = sys.argv[1] if len(sys.argv) > 1 else "log/events_verify/20260702_bucket5"

def med_map(run):
    """corner -> median_ns from a run's case_summary.csv"""
    p = os.path.join(run, "case_summary.csv")
    if not os.path.isfile(p): return {}
    out = {}
    for r in csv.DictReader(open(p)):
        out[r["case"]] = float(r["median_ns"])
    return out

def pmon_map(run):
    p = os.path.join(run, "pmon_summary.csv")
    if not os.path.isfile(p): return {}
    return {r["case"]: r for r in csv.DictReader(open(p))}

def po(v):  # per-op = leading number / replay_samples(4096)
    m = re.match(r'\s*(-?[\d.]+)', str(v or ''))
    return (float(m.group(1)) / 4096.0) if m else 0.0

# locate run dirs by the corners they contain (timestamps differ per machine)
runs = sorted(glob.glob(os.path.join(BASE, "cacheline_state_lat_*")))
host_run = dev_run = fix_run = None
for run in runs:
    m = med_map(run)
    if "S1.S1_S.CXL_R-owned" in m: dev_run = run
    elif "S0.S0_E.S0_R" in m and m.get("S0.S0_E.S0_R", 0) > 60: fix_run = run   # snoop fired (>60)
    elif "S0.S0_I.S0_R" in m: host_run = run
armE = {b: med_map(os.path.join(BASE, f"armE_{b}")) for b in ("device", "evict")}
# armE binary runs write result.rpt not case_summary; parse the CASE marker
def rpt_med(d):
    p = os.path.join(d, "result.rpt")
    if not os.path.isfile(p): return None
    m = re.search(r'median_ns=([\d.]+)', open(p).read())
    return float(m.group(1)) if m else None
armE_med = {b: rpt_med(os.path.join(BASE, f"armE_{b}")) for b in ("device", "evict")}

H = med_map(host_run) if host_run else {}
D = med_map(dev_run) if dev_run else {}
F = med_map(fix_run) if fix_run else {}
Fp = pmon_map(fix_run) if fix_run else {}

L = []  # analysis.md lines
def w(s=""): L.append(s)

w("# Bucket 5 — Snoop issue & response-class matrix: analysis")
w()
w(f"Run base: `{BASE}`  ·  host={os.path.basename(host_run or '?')} "
  f"dev={os.path.basename(dev_run or '?')} fix={os.path.basename(fix_run or '?')}")
w()
w("**Method fix (critical):** the diagonal holder corners (`start_node==op_node`, same "
  "socket) build the holder and run the timed op on the *same* core → L1 hit at the ~22 ns "
  "floor, no snoop. Re-run with `--op-cpu-s0 4 --op-cpu-s1 36` puts the requester on a "
  "distinct same-socket core that misses and genuinely snoops the holder. Frames: host=TSC, "
  "device=FPGA — never subtracted across.")
w()

# ---- Event 24 -------------------------------------------------------------
w("## Event 24 — invalidate response (`SnpInvResp` / `T_inv`)  →  Nailed (requester-visible round trip, topology-split)")
w()
base_S = F.get("S0.S0_S.S0_R")
w(f"Clean-S read baseline (no snoop): `S0.S0_S.S0_R` = {base_S} ns")
w()
w("| topology | corner | frame | median | T_inv |")
w("|---|---|---|---:|---:|")
if D.get("S0.S1_S.CXL_R-shared") and D.get("S0.S1_S.CXL_R-owned"):
    w(f"| device S1-sharer (owned−shared) | S0.S1_S.CXL_R | FPGA | {D['S0.S1_S.CXL_R-owned']}−{D['S0.S1_S.CXL_R-shared']} | **{D['S0.S1_S.CXL_R-owned']-D['S0.S1_S.CXL_R-shared']:.0f}** |")
    w(f"| device S1-sharer (owned−shared) | S1.S1_S.CXL_R | FPGA | {D['S1.S1_S.CXL_R-owned']}−{D['S1.S1_S.CXL_R-shared']} | **{D['S1.S1_S.CXL_R-owned']-D['S1.S1_S.CXL_R-shared']:.0f}** |")
if F.get("S0.S0_S.S0_W"):
    w(f"| host write **on-die** | S0.S0_S.S0_W | TSC | {F['S0.S0_S.S0_W']} | **{F['S0.S0_S.S0_W']-base_S:.0f}** (−clean-S read) |")
if F.get("S0.S1_S.S0_W"):
    w(f"| host write **cross-UPI-alone** | S0.S1_S.S0_W | TSC | {F['S0.S1_S.S0_W']} | ≈64 (leg pred 188) |")
if F.get("S1.S1_S.S0_W"):
    w(f"| host write **UPI-riding** | S1.S1_S.S0_W | TSC | {F['S1.S1_S.S0_W']} | rides existing hop |")
if D.get("S1.S1_S.CXL_W-nc"):
    w(f"| device write invalidate | S1.S1_S.CXL_W-nc | FPGA | {D['S1.S1_S.CXL_W-nc']} | ≈60 (device path) |")
w()
w("**Verdict (adversarially verified):** T_inv is route-dependent. The two **clean twin "
  "anchors** are **on-die ≈ 45** (host write−read, same requester core cpu4, same home) and "
  "**device-path S1-sharer ≈ 60** (owned−shared, where data-fill and directory-update cancel "
  "and only the SnpInv differs — so not T_fill/T_dir). **Cross-UPI ≈ 64 is leg-model-derived** "
  "(185 vs pred 188), *not* a clean subtraction (no `S0.S1_S.S0_R` baseline exists) — the "
  "softest anchor. Caveat: the on-die 45 may fold in a small ownership-grant slice (an RFO "
  "from S grants ownership); a pure SnpInvResp on-die could be ~25. Count side (per-op ÷4096): "
  f"cross-UPI write `S0.S1_S.S0_W` = {po(Fp.get('S0.S1_S.S0_W',{}).get('snoops_sent_all')):.2f} snoops/op "
  "(the max), directionally right but noisy. **Scope (07-02 review):** all three numbers are "
  "**requester-visible round trips** = issue + mesh/UPI route + holder invalidate + response + "
  "grant serialization. The **receiving-side service time** (snoop ingress → invalid done → "
  "response out) is *not* isolated: measurable only on the cross-UPI shape via holder-socket "
  "IPQ *occupancy* residency (`snpinv` probe); the on-die shape's core-side service is "
  "invisible to uncore counters. **Promote In doubt → Nailed (round trip, topology-split; "
  "clean anchors on-die 45 / device 60).**")
w()

# ---- Event 21 -------------------------------------------------------------
w("## Event 21 — clean downgrade response (`E2S` vs `M2S`)  →  Nailed (differential equality only)")
w()
w("| pair | E-holder | M-holder | Δ(M−E) | class |")
w("|---|---:|---:|---:|---|")
def pair(el, ml, lbl):
    e, m = F.get(el), F.get(ml)
    if e and m: w(f"| {lbl} | {e} | {m} | **{m-e:+.0f}** | clean |")
    return (e, m)
e1 = pair("S0.S0_E.S0_R", "S0.S0_M.S0_R", "B1 same-socket read")
pair("S1.S1_E.S1_R", "S1.S1_M.S1_R", "B2 other home read")
pair("S0.S0_E.S0_W", "S0.S0_M.S0_W", "B4 write intent")
if F.get("S0.S0_E.S1_R") and F.get("S0.S0_M.S1_R"):
    w(f"| B3 remote reader (contaminated) | {F['S0.S0_E.S1_R']} | {F['S0.S0_M.S1_R']} | {F['S0.S0_M.S1_R']-F['S0.S0_E.S1_R']:+.0f} | exposed dirty-fwd/wb (evt 22/27) — excluded |")
w()
if e1[0] and base_S:
    w(f"Snoop bundle = E-read {e1[0]} − clean-S read {base_S} = **{e1[0]-base_S:.0f} ns = the `T_edwn` bundle** "
      "(issue + mesh route + holder demote service + response return — serial, because the home "
      "must wait for the response: a silent E→M is possible).")
w("Clean same-socket pairs give Δ(M−E) = +1…+2 (within the Bucket-6 dirty-forward bound "
  "+1…+7). **M2S == E2S confirmed as a *differential*.** The response-alone (E2S) cost is "
  "**not isolated** — it stays inside the 36 bundle until event 20's issue/route split "
  "(holder-IPQ occupancy / holder-distance regression). Promote In doubt → Nailed "
  "(equality only; scope corrected in the 07-02 review).")
w()
w("*Adversarial refinement:* the equality holds on the **median/critical-path** premium — "
  "M's distribution is slightly heavier (mean +4.5, p95 145 vs 133), i.e. the dirty M→S "
  "writeback is occasionally exposed in the tail, so it is not bit-for-bit `==`. The "
  "remote-reader pair (B3) shows M **faster** by 20 (152 vs 132): that is a **data-sourcing** "
  "difference (E pays a DRAM-read leg, M forwards dirty-in-snoop = −H_dram), *not* a "
  "downgrade-response difference — its appearance only where sourcing differs reinforces that "
  "the response itself is E/M-invariant. (The write pair 80/81 is technically an *invalidate* "
  "E/M→I, corroborative of the same posted-writeback mechanism.)")
w()

# ---- Event 28 -------------------------------------------------------------
w("## Event 28 — ownership grant / RFO (`T_own`)  →  Nailed (number)")
w()
w("| corner | I-read | I-write | T_own = W−R |")
w("|---|---:|---:|---:|")
def twin(rl, wl, lbl):
    r, wv = H.get(rl), H.get(wl)
    if r and wv: w(f"| {lbl} | {r} | {wv} | **{wv-r:+.0f}** |")
twin("S0.S0_I.S0_R", "S0.S0_I.S0_W", "S0 local home")
twin("S1.S1_I.S1_R", "S1.S1_I.S1_W", "S1 local home")
twin("S0.S1_I.S1_R", "S0.S1_I.S1_W", "remote home")
twin("HDM.S1_I.S1_R", "HDM.S1_I.S1_W", "HDM zero control")
w()
w("**Verdict (adversarially verified):** T_own ≈ **20-24 ns** (local, cold-cluster stable), "
  "and the **HDM control ≈ 0** (tight IQR; DCOH grants M locally) anchors it at zero. Matches "
  "the leg-model `T_own` = 18. The remote endpoint softens from 25 → **~16 ns** after removing "
  "a prefetch warm-hit asymmetry in the read twin (33 % warm hits vs 0 % on the write twin) — "
  "so the honest range is **~16-24 ns**, remote being the softest anchor. **Mechanism NOT "
  "discriminated:** the OSB-RspI-tail attribution for the local arm has *no PMC support in "
  "this run* — per-op `osb_bcst` on the I-twins reads ~0.006-0.023/op (noise floor: the "
  "single-CHA calib undercounts the spread OSB figure at 1 op; the count-level fact that "
  "local I requests fire OSB is Bucket 2's, event 26). Even a perfect count could not "
  "discriminate: the R and W twins both fire OSB — the delta is a *wait*, not an extra "
  "event, so it is invisible to count-based PMC by construction. And the remote arm (no "
  "OSB, pure E-grant, ~16) ≈ the local arm (20-24), so the data is equally consistent with "
  "'both arms are generic ownership-grant serialization'. Discriminator = the `rfo` "
  "TOR-residency case (does the wait sit home-side or requester-side). "
  "Promote In doubt → Nailed (number).")
w()

# ---- Event 20 -------------------------------------------------------------
w("## Event 20 — snoop issue / dispatch  →  In doubt (issue/route envelope)")
w()
w("The event-24 host-S write topology holds the response class fixed (always SnpInv) and "
  "varies only the route, so it prices **issue + route**: on-die ≈ 45, cross-UPI-alone ≈ 64. "
  "The pure **dispatch vs response-service** split needs a home-TOR vs holder-IPQ residency "
  "cut, which the sweep does not provide (it emits IPQ *inserts*, not occupancy). "
  "**Verdict:** Not tested → In doubt (issue+route envelope 45 on-die / 64 cross-UPI, "
  "count-confirmed shape); the standalone dispatch latency needs the `snpinv` residency "
  "probe (Phase C).")
w()

# ---- Event 23 -------------------------------------------------------------
w("## Event 23 — F-state data forward (`FSnpDataFwdResp`)  →  Blocked")
w()
w("| build | corner S0.S0_S.S1_R | median | note |")
w("|---|---|---:|---|")
w(f"| device  | cross-socket read | {armE_med.get('device')} | dir_update/imc_writes huge → directory/writeback contamination |")
w(f"| two_core | cross-socket read | {F.get('S0.S0_S.S1_R') or H.get('S0.S0_S.S1_R')} | two same-socket sharers |")
w(f"| evict   | cross-socket read | {armE_med.get('evict')} | single genuine-S survivor |")
w()
w("A build-dependent read spread exists (~118–172 ns), but **`llc_f` reads 0 everywhere** "
  "(the F-class counter is dead — F folds into `llc_s`), so the spread cannot be attributed "
  "to an F forward vs plain clean-S forwarding; the device build is further contaminated by "
  "directory/writeback state. **Verdict:** Not tested → Blocked (no F-class counter + no "
  "clean F construction), as the verification plan anticipated.")
w()

open(os.path.join(BASE, "analysis.md"), "w").write("\n".join(L) + "\n")

# ---- event_status.csv -----------------------------------------------------
rows = [
 ("20","snoop issue/dispatch","Not tested","In doubt","45-64","issue+route envelope",
  "event-24 topology holds response fixed: on-die 45 / cross-UPI 64; dispatch-vs-service not split",
  "no holder-IPQ occupancy in sweep","snpinv TOR-residency probe (home-TOR vs holder-IPQ)"),
 ("21","clean downgrade (E2S/M2S)","In doubt","Nailed (differential equality)","36 (bundle)","M2S==E2S differential; 36 = T_edwn bundle (issue+route+demote+response)",
  "M matches E (Δ+1..+2) on clean pairs -> M2S==E2S; E-read 82 - clean-S 46 = 36 is the whole serial snoop bundle, NOT the response alone","response-alone not isolated (needs event-20 issue/route split)",
  "holder-IPQ occupancy (snpinv case) + holder-distance mesh regression"),
 ("23","F-state data forward","Not tested","Blocked","-","-",
  "build spread 118/127/172 but llc_f dead (F folds into llc_s); device build wb-contaminated","no F-class counter; no clean F build",
  "F-class response counter (unavailable) or device-bias taps"),
 ("24","invalidate response (SnpInvResp)","In doubt","Nailed (round trip)","45-64","T_inv requester-visible round trip (issue+route+invalidate+response+grant), topology-split",
  "clean twins: on-die host write 91-46=45, device owned-shared 497-437=60; cross-UPI 185 (~64, leg-model-derived, softest)","receiving-side invalidation service time not isolated",
  "holder-IPQ occupancy (snpinv case, cross-UPI shape); on-die core-side service invisible to uncore PMON"),
 ("28","ownership grant/RFO (T_own)","In doubt","Nailed","16-24","host RFO ownership tail",
  "I-twin W-R: local 20/24 (cold-stable), remote ~16 (cold-cluster; raw 25 has prefetch warm-hit asymmetry), HDM 0 (zero control)","mechanism (OSB vs grant) model-inferred, not timed",
  "rfo TOR-residency probe (grant-side vs OSB-RspI)"),
]
with open(os.path.join(BASE, "event_status.csv"), "w", newline="") as f:
    cw = csv.writer(f)
    cw.writerow(["event_id","event_name","old_status","new_status","delay_ns","delay_kind",
                 "evidence","blocking_gap","next_probe"])
    cw.writerows(rows)

print("wrote", os.path.join(BASE, "analysis.md"))
print("wrote", os.path.join(BASE, "event_status.csv"))
print("\n=== event_status.csv ===")
print(open(os.path.join(BASE, "event_status.csv")).read())
