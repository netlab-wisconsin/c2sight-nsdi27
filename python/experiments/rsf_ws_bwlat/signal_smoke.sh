#!/bin/bash
# Hardware signal smoke, execution plan section 12.2 item C5.
#
# Asserts, after a SIGINT'd run, all five of:
#   1. exit status is non-zero (130) -- so the runner will not reduce it
#   2. NO admitted row is shorter than the 2 s work floor
#   3. MSR 0x1a4 is back at its as-found value
#   4. MSR 0x620 is back at its as-found value
#   5. MSR 0x2ff0 bit 0 (the global PMON freeze) is clear
#
# Run from the repo root, as root.
set -u
cd "$(dirname "$0")/../../.."
OUT=log/rsf_ws_bwlat/smoke_signal_$(date -u +%Y%m%d_%H%M%S)
fail=0
chk(){ if [ "$1" = 0 ]; then echo "  PASS $2"; else echo "  FAIL $2"; fail=1; fi; }

A4=$(rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
U0=$(rdmsr -p 0 0x620); U1=$(rdmsr -p 32 0x620)
echo "as-found: 0x1a4=[$A4] 0x620=[$U0 $U1]"

./bin/rsf_ws_bwlat_probe --mode queue --op read --reps 1 --ceiling-mops 236 \
    --passes primary --min-work-s 2 --max-work-s 5 --max-warm-s 3 \
    --out-dir "$OUT" >/dev/null 2>&1 &
PROBE=$!
sleep 35
kill -INT "$PROBE"
wait "$PROBE"; RC=$?

[ "$RC" -ne 0 ]; chk $? "1. exit status is non-zero (got $RC)"

python3 - "$OUT" <<'PY'
import csv, sys
rows=[r for r in csv.DictReader(open(sys.argv[1]+"/result.csv"))
      if r.get("perf_admitted")=="1" and r.get("work_ns")]
short=[(r["logical_cell_id"], float(r["work_ns"])/1e9) for r in rows
       if float(r["work_ns"]) < 2e9]
print("  admitted rows:", len(rows), "| shorter than 2 s:", len(short))
for c,s in short[:5]: print(f"    {c} {s:.3f}s")
sys.exit(1 if short else 0)
PY
chk $? "2. no admitted row is shorter than the 2 s floor"

N=$(rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
[ "$N" = "$A4" ]; chk $? "3. 0x1a4 restored ([$N] vs [$A4])"
V0=$(rdmsr -p 0 0x620); V1=$(rdmsr -p 32 0x620)
[ "$V0" = "$U0" ] && [ "$V1" = "$U1" ]; chk $? "4. 0x620 restored ([$V0 $V1] vs [$U0 $U1])"
F0=$(rdmsr -p 0 0x2ff0); F1=$(rdmsr -p 32 0x2ff0)
[ $(( 0x$F0 & 1 )) -eq 0 ] && [ $(( 0x$F1 & 1 )) -eq 0 ]; chk $? "5. PMON freeze bit clear ($F0 $F1)"

# Either form counts. The probe prints the per-cell "DISCARDED (interrupted)"
# line only when the signal lands INSIDE a window; landing between cells still
# has to leave the run-level note, and which of the two happens is a race with
# the sleep above, not a property of the code under test.
grep -qE "DISCARDED \(interrupted\)|was DISCARDED, not written" "$OUT/report.txt"
chk $? "6. the running cell was DISCARDED, not written"

# ---- ds rev 2: the same signal, with workers parked on the epoch credit ----
#
# `balanced_unpaced` adds a place a worker can be BLOCKED that the queue mode
# above never reaches: inside credit_gate(), running ballast and waiting for
# the pool's slowest to catch up. That is the same shape as the lost wakeup
# this pool already paid for once, so a SIGINT arriving while workers sit there
# has to unwind exactly like any other -- and the interrupted cell must still
# not be published.
OUT2=log/rsf_ws_bwlat/smoke_signal_credit_$(date -u +%Y%m%d_%H%M%S)
# Enough cells that it CANNOT finish before the kill -- a run that completes
# first leaves nothing to interrupt and the check would pass vacuously.
./bin/rsf_ws_bwlat_probe --mode ac --op read --paths s0_hdm \
    --ac-modes balanced_unpaced --ws-mb 16,18,20,22 --reps 4 --dense-reps 4 \
    --epoch-group 32 --epoch-lead-max 1 --lowrate-ops-s 1e7 \
    --passes primary --min-work-s 2 --max-work-s 5 --max-warm-s 3 \
    --out-dir "$OUT2" >/dev/null 2>&1 &
PROBE2=$!
sleep 30
kill -INT "$PROBE2"
wait "$PROBE2"; RC2=$?

[ "$RC2" -ne 0 ]; chk $? "7. credit-mode run exits non-zero (got $RC2)"
# The park timeout is 10 s; if a worker were stuck waiting for a credit that
# will never arrive, the run would sit there instead of ending promptly.
grep -qE "DISCARDED \(interrupted\)|was DISCARDED, not written" "$OUT2/report.txt"
chk $? "8. the credit-mode cell unwound and was not published"
N2=$(rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
[ "$N2" = "$A4" ]; chk $? "9. 0x1a4 restored after the credit-mode run ([$N2] vs [$A4])"

echo "signal_smoke: $([ $fail = 0 ] && echo ok || echo FAILED)  -> $OUT $OUT2"
exit $fail
