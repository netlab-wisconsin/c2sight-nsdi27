#!/bin/bash
# wowrinvf_breakdown v1 — per-corner device-write residency + trace run.
# Usage: run_v1.sh <run_dir> <pmon_reps> <tests> corner[,corner...]
#   corner = <start_node>:<start_state>:<wr_hint>   e.g. S1:E:nc
set -u
REPO=$(cd "$(dirname "$0")/../../.." && pwd) || exit 1
RUN=$1; REPS=$2; TESTS=$3; CORNERS=$4
BIN=$REPO/bin/cacheline_state_latency
mkdir -p "$RUN"
# ---- uncore pin (MSR 0x620, min=max), restore as-found on exit ----
U0=$(sudo rdmsr -p 0 0x620); U32=$(sudo rdmsr -p 32 0x620)
echo "uncore 0x620 as-found: cpu0=0x$U0 cpu32=0x$U32" | tee -a "$RUN/rig.txt"
pin() { local v=$((16#$1)); local maxr=$((v & 0x7F)); printf '0x%x' $(( (v & ~0x7F00) | (maxr<<8) )); }
restore() { sudo wrmsr -p 0 0x620 0x$U0; sudo wrmsr -p 32 0x620 0x$U32;
            echo "uncore 0x620 restored: cpu0=$(sudo rdmsr -p 0 0x620) cpu32=$(sudo rdmsr -p 32 0x620)" | tee -a "$RUN/rig.txt"; }
trap restore EXIT
sudo wrmsr -p 0 0x620 $(pin $U0); sudo wrmsr -p 32 0x620 $(pin $U32)
echo "uncore 0x620 pinned: cpu0=$(sudo rdmsr -p 0 0x620) cpu32=$(sudo rdmsr -p 32 0x620)" | tee -a "$RUN/rig.txt"
echo "msr_1a4_before_run: $(sudo rdmsr -a 0x1a4 | sort | uniq -c | tr '\n' ' ')" | tee -a "$RUN/rig.txt"
echo "bar COMMAND: $(sudo setpci -s 0000:bd:00.1 COMMAND)" | tee -a "$RUN/rig.txt"
echo "git: $(git -C $REPO rev-parse --short HEAD)  start: $(date -Is)" | tee -a "$RUN/rig.txt"
IFS=',' read -ra LIST <<< "$CORNERS"
for c in "${LIST[@]}"; do
  IFS=':' read -r node state hint <<< "$c"
  name="S1.${node}_${state}.CXL_W-${hint}"
  out="$RUN/$name"; mkdir -p "$out"
  echo "[$(date +%H:%M:%S)] $name ..." | tee -a "$RUN/rig.txt"
  sudo "$BIN" --home S1 --start-node "$node" --start-state "$state" --op-node CXL --op W \
       --dev-wr-hint "$hint" --tests "$TESTS" --iters 64 --pmon-reps "$REPS" \
       --pmon-cha-calib --cha-bucket 8 --trace --out-dir "$out" > "$out/stdout.txt" 2> "$out/stderr.txt"
  rc=$?
  echo "[$(date +%H:%M:%S)] $name rc=$rc $(grep -o 'timed: .*' "$out"/*.rpt 2>/dev/null | head -1)" | tee -a "$RUN/rig.txt"
done
echo "msr_1a4_after_run: $(sudo rdmsr -a 0x1a4 | sort | uniq -c | tr '\n' ' ')" | tee -a "$RUN/rig.txt"
echo "end: $(date -Is)" | tee -a "$RUN/rig.txt"
