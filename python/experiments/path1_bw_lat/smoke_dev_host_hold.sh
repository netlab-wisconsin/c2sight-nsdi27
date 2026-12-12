#!/bin/bash
# Smoke the --host-hold device path BEFORE spending 30 runs on it.
#
# Three questions, one cell each, ~1 minute total:
#   1. does the placement establish and the cell complete at all?
#   2. is the latency BELOW the matched cold-DRAM cell's?  That gap is the
#      whole evidence that a host cache, not memory, served the device.  It is
#      measured here rather than inferred from the iMC counter, because that
#      counter is socket-wide and this mode puts 32 dirtying holder cores on
#      the same controller -- a host-held cell reads cas/op 2.25 where path2's
#      genuine cold-DRAM cell reads 1.02, so the counter separates nothing.
#   3. do the three levels differ from each other at all?  They may not:
#      from the device's side a snoop is answered from wherever the core holds
#      the line, so L1 and L2 can be one number.  If they are, that is the
#      result, and the separable boundary is core-held vs LLC vs DRAM.
#
# Node 0 only -- zero DIMMA1 exposure while the mechanism is still unproven.
set -u
cd "$(dirname "$0")/../../.."
BIN=bin/device_bw_lat_probe
OUT=${1:-log/path1_bw_lat/dev_smoke_$(date +%Y%m%d_%H%M)}
H32=$(seq -s, 0 31)
H8=$(seq -s, 0 7)

run () {   # $1 tag  $2 ws  $3 hold  $4 extra
  echo "=== $1 ==="
  sudo -n $BIN --out-dir "$OUT/$1" \
      --row d__s0dram --hint nc --ws-bytes "$2" --victim-frac 0.5 \
      --host-hold "$3" --rates "off,100" --reps 1 $4 \
      2>&1 | tail -6
  [ -f "$OUT/$1/result.csv" ] && python3 - "$OUT/$1/result.csv" <<'PY'
import csv, sys
for r in csv.DictReader(open(sys.argv[1])):
    print("   rate=%-6s bw=%-8s lat_p50=%-8s cas/op=%-7s valid=%s %s"
          % (r["rate_mops_target"], r["bw_total_gb_s"], r["lat_p50_ns"],
             r["imc_cas_rd_per_op"], r["valid"], r["invalid_reason"][:60]))
PY
  sync
}

run L1_none  1048576  "host_dirty_split:32:$H32" ""
run L1_cold  1048576  "cold"                      ""
run L2_none  25165824 "host_dirty_split:32:$H32" ""
run L2_cold  25165824 "cold"                      ""
run LLC_none 25165824 "host_llc_split:8:$H8"     ""
run LLC_cold 25165824 "cold"                      ""
run L1_ccwr  1048576  "host_dirty_split:32:$H32" \
     "--interf-group inwin_wr --interf-cpus $(seq -s, 64 71) --interf-threads 8 --interf-target 2.0"

echo "=== SMOKE DONE: $OUT ==="
