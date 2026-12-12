#!/usr/bin/env bash
# scripts/dualport_rerun_gate.sh — E0 of the 800 Mops/s rerun plan.
#
# NOTHING IN THE RERUN MEANS ANYTHING UNTIL THIS PASSES.  Its four checks are
# the four ways a dual-port bandwidth number can be wrong while looking right:
#
#   1. BSTAT dead        -> every per-port figure reads 0, so "port 0 never
#                           fired" is indistinguishable from "the instrument is
#                           off".  tests/smoke/tgen_bstat_smoke is the gate.
#   2. Uncore unpinned   -> the host backpressures the CXL IP's AR channel and
#                           the SAME binary returns x1.00 instead of x1.98, with
#                           a textbook shared-issue-slot signature, stable to
#                           0.2 %.  The tell is ar_stall != 0 on the nc ruler.
#   3. Ruler drifted     -> if the single-port arm does not reproduce the repo's
#                           398 Mops/s anchor, the dual number is not on the
#                           same ruler as anything already published and the
#                           comparison is void.
#   4. Serialized        -> a leaked TGEN_MODE[0] pins each port to ONE
#                           outstanding request.  The batch still reports
#                           SUCCESS and every identity still holds; the only
#                           tell is RD_INFLIGHT_MAX at the floor.
#
# Usage:  sudo scripts/dualport_rerun_gate.sh [BDF]
set -u
BDF="${1:-0000:bd:00.1}"
cd "$(dirname "$0")/.."
RC=0
OUT="log/dualport_rerun/gate_$(date +%Y%m%d_%H%M%S)"
mkdir -p "$OUT"

say() { printf '\n=== %s ===\n' "$*"; }
fail() { printf '[FAIL] %s\n' "$*"; RC=1; }
pass() { printf '[ok]   %s\n' "$*"; }

say "0. nobody else is driving the device"
# One TGEN task FSM, one set of CLST counters, one uncore PMON freeze bit.  Two
# drivers interleaving register writes wedged this box past every software
# recovery on 2026-08-08 and cost a power cycle.
if pgrep -x bw_run >/dev/null || pgrep -x cacheline_state_latency >/dev/null \
   || pgrep -x coh_runner >/dev/null || pgrep -x tgen_test >/dev/null; then
    ps -eo pid=,comm=,args= | grep -E 'bw_run|cacheline_state_latency|coh_runner|tgen_test' | grep -v grep
    fail "another process is driving the TGEN — refusing"
    exit 1
fi
pass "no other device user"

say "1. prerequisites: msr module, BAR armed, PMON unfrozen, hugepages"
modprobe msr 2>/dev/null || true
setpci -s "$BDF" COMMAND=0x006 || fail "setpci COMMAND=0x006"
# Our own tools leave MSR 0x2ff0 bit 0 set on exit, and it can READ zero while
# the counters are still dead — so write it unconditionally, never check first.
wrmsr -p 0  0x2ff0 0 2>/dev/null || fail "wrmsr 0x2ff0 (pkg0)"
wrmsr -p 32 0x2ff0 0 2>/dev/null || fail "wrmsr 0x2ff0 (pkg1)"
for n in 0 1; do
    f=/sys/devices/system/node/node$n/hugepages/hugepages-2048kB/nr_hugepages
    cur=$(cat "$f" 2>/dev/null || echo 0)
    [ "$cur" -lt 64 ] && echo 64 > "$f" 2>/dev/null
    printf '   node%s nr_hugepages %s -> %s\n' "$n" "$cur" "$(cat "$f" 2>/dev/null)"
done
python3 scripts/dev_ready.py "$BDF" > "$OUT/dev_ready_before.txt" 2>&1 \
    && pass "FSM idle" || fail "device not ready — see $OUT/dev_ready_before.txt"

say "2. bitstream identity"
# An all-ones TIMESTAMP is an UNARMED BAR, not a dead FPGA.
grep -iE 'timestamp|ready|state' "$OUT/dev_ready_before.txt" || true

say "3. BSTAT smoke (the 45-counter file and its identities)"
if [ -x bin/tgen_bstat_smoke ]; then
    if bin/tgen_bstat_smoke --bdf "$BDF" > "$OUT/bstat_smoke.txt" 2>&1; then
        pass "tgen_bstat_smoke"
    else
        tail -25 "$OUT/bstat_smoke.txt"; fail "tgen_bstat_smoke (see $OUT/bstat_smoke.txt)"
    fi
else
    fail "bin/tgen_bstat_smoke missing — run 'make tests'"
fi

say "4. uncore pinned to 2.3 GHz (0x620 = 0x1717)"
for c in 0 32; do
    before=$(rdmsr -p $c 0x620 2>/dev/null || echo "?")
    wrmsr -p $c 0x620 0x1717 2>/dev/null || fail "wrmsr 0x620 cpu$c"
    printf '   cpu%-3s 0x620: %s -> %s\n' "$c" "$before" \
           "$(rdmsr -p $c 0x620 2>/dev/null || echo '?')"
done

say "5. the reference measurement: dualport_bw on the nc ruler"
# THE discriminating hint.  An allocating hint hides the port question behind
# the DCOH's ~127 Mops/s allocation clamp, so it cannot answer this.
if [ -x bin/dualport_bw ]; then
    bin/dualport_bw --bdf "$BDF" --node 1 --ws-bytes $((8*1024*1024)) \
        --hint nc --reps 3 2>&1 | tee "$OUT/dualport_bw.txt"
    grep -q "THE SECOND PORT IS REAL" "$OUT/dualport_bw.txt" \
        && pass "second port real" \
        || fail "dualport_bw did not print the REAL verdict — read $OUT/dualport_bw.txt §4 before anything else"
else
    fail "bin/dualport_bw missing — run 'make tests'"
fi

say "6. the same corner through bw_run, both ports, with both witnesses"
# This is the check that matters for the rerun: dualport_bw and bw_run are two
# different drivers of the same hardware, and only bw_run's numbers go in the
# CSVs the figures are built from.  If they disagree, the harness is the bug.
CSV="$OUT/gate.csv"
for P in 1 2; do
    bin/bw_run --bdf "$BDF" --actor device --dir rd --hint nc --target dram:1 \
        --setup cold --ws-bytes $((32*1024*1024)) --hp 2M \
        --loops 400 --max-times 262144 --chain queued --ports $P --imc \
        --case "E0.gate.p$P" --tag E0 --notes "dp;phase=E0;corner=E0.gate;ports=$P;rep=0" \
        --csv "$CSV" > "$OUT/bw_run_p$P.txt" 2>&1 \
        || fail "bw_run --ports $P (see $OUT/bw_run_p$P.txt)"
    grep -E 'complete_mops|Mops|duty|bstat_p|imc_cas_rd_per_op' "$OUT/bw_run_p$P.txt" | tail -4
done

say "7. verdict"
python3 - "$CSV" <<'PY'
import sys, os
sys.path.insert(0, os.path.join(os.getcwd(), "python", "bandwidth"))
from bw_sweep import parse_bw_csv, parse_notes
try:
    rows = parse_bw_csv(sys.argv[1])
except OSError as e:
    print("[FAIL] no CSV: %s" % e); sys.exit(1)
by = {}
for r in rows:
    n = parse_notes(r.get("notes") or "")
    if n.get("phase") != "E0":
        continue
    by[int(n.get("ports", 0))] = (r, n)
bad = []
for p, (r, n) in sorted(by.items()):
    mops = r.get("complete_mops")
    print("  ports=%d  %8.1f Mops/s  %6.2f GiB/s  duty=%s  cas/op=%s  "
          "p1_stall=%s p0_stall=%s inflight=%s p0=%s"
          % (p, mops or 0, r.get("equiv_gibs") or 0, n.get("duty"),
             n.get("imc_cas_rd_per_op"), n.get("bstat_p1_ar_stall_frac"),
             n.get("bstat_p0_ar_stall_frac"), n.get("bstat_rd_inflight_max"),
             n.get("bstat_p0")))
    if n.get("bstat_ok") != "1":
        bad.append("ports=%d has no BSTAT" % p)
    if n.get("bstat_identities"):
        bad.append("ports=%d BSTAT identities FAILED" % p)
    for k in ("bstat_p1_ar_stall_frac", "bstat_p0_ar_stall_frac"):
        v = n.get(k)
        if v not in (None, "") and float(v) > 0.02:
            bad.append("ports=%d %s=%s on the nc ruler — the HOST uncore is "
                       "the limiter, not the ports" % (p, k, v))
    if float(n.get("bstat_rd_inflight_max") or 0) <= 8:
        bad.append("ports=%d RD_INFLIGHT_MAX at the floor — suspect a leaked "
                   "TGEN_MODE[0] SERIALIZE" % p)
    cas = n.get("imc_cas_rd_per_op")
    if cas not in (None, "") and float(cas) < 0.9:
        bad.append("ports=%d cas/op=%s — this row did not reach DRAM, so its "
                   "GiB/s is not a memory rate" % (p, cas))
if 2 in by and by[2][1].get("bstat_p0") != "engaged":
    bad.append("the two-port row's port 0 is %r, not 'engaged'"
               % by[2][1].get("bstat_p0"))
if 1 in by and 2 in by:
    m1, m2 = by[1][0]["complete_mops"], by[2][0]["complete_mops"]
    if m1: print("\n  scaling x%.2f  (%.1f -> %.1f Mops/s)" % (m2/m1, m1, m2))
    # The ANCHOR check.  Not "is the dual number big" but "is the single number
    # the same one the repo already published" — without that, the dual number
    # is not on the same ruler as any earlier result.
    if m1 and not (380.0 <= m1 <= 410.0):
        bad.append("single-port arm is %.1f Mops/s, outside the repo's "
                   "398 +- 3 %% anchor — the ruler moved" % m1)
    if m1 and m2 and m2/m1 < 1.5:
        bad.append("scaling is only x%.2f; read dualport_issue_rate.md §4 "
                   "(the idle-uncore trap) before believing it" % (m2/m1))
for b in bad:
    print("[FAIL] %s" % b)
print("\n[E0 %s]" % ("PASS" if not bad else "FAIL"))
sys.exit(1 if bad else 0)
PY
[ $? -ne 0 ] && RC=1

say "8. restore the uncore"
for c in 0 32; do wrmsr -p $c 0x620 0x817 2>/dev/null; done
printf '   cpu0 0x620 -> %s\n' "$(rdmsr -p 0 0x620 2>/dev/null || echo '?')"

printf '\nartifacts: %s\n' "$OUT"
[ $RC -eq 0 ] && echo "E0 GATE PASSED — the rerun may proceed" \
              || echo "E0 GATE FAILED — do not run the rerun"
exit $RC
