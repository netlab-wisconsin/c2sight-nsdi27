#!/usr/bin/env bash
# Capture a hardware behaviour baseline for the refactor.
#
# Why 3 reps: the acceptance criterion "median within 5 %" is meaningless
# without knowing the natural run-to-run spread. The 3 reps ARE the control --
# if a corner naturally moves 8 % between reps, a 5 % post-migration delta
# proves nothing.
#
# Usage: bash scripts/capture_hw_baseline.sh <outdir>
# Ordering is deliberate: HDM device-targeting corners run LAST, so a DCOH
# wedge cannot cost us the rest of the baseline.
set -u
OUT=${1:-log/refactor_hw_baseline}
BDF=0000:bd:00.1
REPS=3
rm -rf "$OUT"; mkdir -p "$OUT"

sudo setpci -s $BDF COMMAND=0x006 >/dev/null 2>&1
sudo wrmsr -p 0 0x2ff0 0 2>/dev/null; sudo wrmsr -p 32 0x2ff0 0 2>/dev/null

# ---- cacheline_state_latency ------------------------------------------------
# home start_node start_state op_node op   (op-cpu picked per op_node)
CSL_HOST=(
  "S0 S1 M   S0 R"
  "S0 S0 E   S1 R"
  "S0 S0 S   S0 R"
  "S0 S0 I   S0 R"
  "S1 S0 M   S1 R"
  "S0 S0 E   S0 W"
  "HDM S0 M  S0 R"
  "HDM S0 E  S1 R"
)
CSL_DEV=(
  "S0 CXL S  S0 R"
  "S0 S1 M   CXL R"
  "S0 S0 E   CXL R"
  "S0 CXL S  S0 F"
)
CSL_HDM_DEV=(
  "HDM CXL M S0 R"
  "HDM S0 M  CXL R"
  "HDM S0 E  CXL R"
)

run_csl() {
    local tag=$1; shift
    for spec in "$@"; do
        set -- $spec
        local home=$1 sn=$2 ss=$3 on=$4 op=$5
        local name="${home}.${sn}_${ss}.${on}_${op}"
        local opcpu=-1
        [ "$on" = "S0" ] && opcpu=4
        [ "$on" = "S1" ] && opcpu=36
        for r in $(seq 1 $REPS); do
            local d="$OUT/csl/${name}/rep$r"
            mkdir -p "$d"
            local extra=""
            [ "$opcpu" -ge 0 ] && extra="--op-cpu $opcpu"
            timeout 300 sudo ./bin/cacheline_state_latency \
                --home "$home" --start-node "$sn" --start-state "$ss" \
                --op-node "$on" --op "$op" $extra \
                --cpu-s0 0 --cpu-s1 32 --tests 32 --iters 64 --pmon-reps 3 \
                --bdf $BDF --out-dir "$d" >"$d/stdout.txt" 2>&1
            echo "rc=$?" >>"$d/stdout.txt"
        done
        local meds
        meds=$(grep -ho 'median_ns=[0-9.]*' "$OUT/csl/${name}"/rep*/stdout.txt \
               | head -$REPS | cut -d= -f2 | tr '\n' ' ')
        printf '%-22s %s medians: %s\n' "$name" "[$tag]" "$meds" | tee -a "$OUT/csl_summary.txt"
    done
}

echo "=== cacheline_state_latency: host corners ===" | tee -a "$OUT/csl_summary.txt"
run_csl host "${CSL_HOST[@]}"
echo "=== cacheline_state_latency: device corners (host-DRAM homed) ===" | tee -a "$OUT/csl_summary.txt"
run_csl dev "${CSL_DEV[@]}"

# ---- bw_run -----------------------------------------------------------------
echo "=== bw_run ===" | tee -a "$OUT/bw_summary.txt"
BW=(
  "--actor device --dir rd --hint nc     --ws-bytes 8M --hp 2M --loops 4"
  "--actor device --dir rd --hint shared --ws-bytes 8M --hp 2M --loops 4"
  "--actor device --dir rd --hint owned  --ws-bytes 8M --hp 2M --loops 4"
  "--actor device --dir rd --hint shared --ws-bytes 2M --window-bytes 256K --hp 2M --loops 8"
  "--actor device --dir rd --hint shared --ws-bytes 2M --window-bytes 384K --hp 2M --loops 8"
  "--actor device --dir wr --hint nc     --ws-bytes 8M --hp 2M --loops 4"
  "--actor host   --dir rd --target dram:1 --ws-bytes 64M --hp 2M --threads 4 --duration-ms 500"
)
i=0
for spec in "${BW[@]}"; do
    i=$((i+1))
    for r in $(seq 1 $REPS); do
        d="$OUT/bw/case$i/rep$r"; mkdir -p "$d"
        timeout 300 sudo ./bin/bw_run --bdf $BDF $spec --csv "$d/bw.csv" \
            >"$d/stdout.txt" 2>&1
        echo "rc=$?" >>"$d/stdout.txt"
    done
    vals=$(grep -ho 'mops=[0-9.]*' "$OUT/bw/case$i"/rep*/stdout.txt | cut -d= -f2 | tr '\n' ' ')
    [ -z "$vals" ] && vals=$(grep -ho 'MOPS[^ ]*' "$OUT/bw/case$i"/rep1/stdout.txt | head -3 | tr '\n' ' ')
    printf 'case%-2d %-72s mops: %s\n' "$i" "$spec" "$vals" | tee -a "$OUT/bw_summary.txt"
done

# ---- coh_runner -------------------------------------------------------------
echo "=== coh_runner ===" | tee -a "$OUT/coh_summary.txt"
CELLS=(
  "RAR.A.Hc.RD_SHARED.host"
  "RAW.A.Hc.RD_OWNED.host"
  "WAR.B.Hc.WR_NC.host"
)
for cell in "${CELLS[@]}"; do
    for r in $(seq 1 $REPS); do
        d="$OUT/coh/$cell/rep$r"; mkdir -p "$d"
        timeout 300 sudo ./bin/coh_runner $BDF --cell "$cell" --repeats 2 \
            >"$d/stdout.txt" 2>&1
        echo "rc=$?" >>"$d/stdout.txt"
    done
    h2d=$(grep -ho 'h2d=[0-9]*' "$OUT/coh/$cell"/rep*/stdout.txt | cut -d= -f2 | tr '\n' ' ')
    printf '%-28s h2d: %s\n' "$cell" "$h2d" | tee -a "$OUT/coh_summary.txt"
done

# ---- HDM device-targeting corners LAST (wedge risk) -------------------------
echo "=== cacheline_state_latency: HDM device corners (WEDGE RISK - run last) ===" \
    | tee -a "$OUT/csl_summary.txt"
run_csl hdmdev "${CSL_HDM_DEV[@]}"

# ---- device health check ----------------------------------------------------
echo "=== post-baseline device health ===" | tee -a "$OUT/health.txt"
sudo setpci -s $BDF COMMAND 2>&1 | tee -a "$OUT/health.txt"
timeout 60 sudo ./bin/tgen_test $BDF >"$OUT/health_tgen.txt" 2>&1
echo "tgen_test rc=$?" | tee -a "$OUT/health.txt"
grep -iE "DEVICE_READY|SUCCESS|FAIL|TIMEOUT" "$OUT/health_tgen.txt" | head -5 | tee -a "$OUT/health.txt"

echo "BASELINE CAPTURE DONE -> $OUT"
