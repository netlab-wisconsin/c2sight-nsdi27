#!/usr/bin/env bash
# Bucket 5 — snoop issue & response-class matrix. Reproducibility driver.
# Ran 2026-07-02. Host-only backbone (proven tools, no new code).
#
# CRITICAL FIX vs the original plan: the diagonal holder corners
# (start_node==op_node, same socket) MUST pass --op-cpu-s0 4 --op-cpu-s1 36 so the
# timed requester is a DISTINCT same-socket core that snoops the holder. Without it
# the read is a ~22 ns same-core L1 hit and NO snoop fires (events 21/24 look wrong).
#
# Frames: host corners = TSC ns; device (op_node=CXL) = FPGA ns. Never subtract across.
# HARDWARE-GATED: run alone; clears freeze MSR 0x2ff0 after every step.
set -u
cd "$(dirname "$0")/../.." || exit 1
OUT_BASE="log/events_verify/$(date +%Y%m%d)_bucket5"
mkdir -p "$OUT_BASE"

clearfreeze(){ sudo wrmsr -p 0 0x2ff0 0; sudo wrmsr -p 32 0x2ff0 0; }
exclusive(){ ps -eo pid,comm | grep -E 'cacheline_stat|tor_residency|host_s_build|imc_cas|coh_runner|cha_mon|latency_refs' | grep -v grep; }
trap clearfreeze EXIT

if [ -n "$(exclusive)" ]; then echo "ABORT: hardware busy"; exclusive; exit 1; fi
sudo setpci -s 0000:bd:00.1 COMMAND=0x006           # enable BAR (PCIe reset clears it)
{ echo "governor: $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)";
  echo "uncore 0x620 S0/S1: $(sudo rdmsr -p 0 0x620) $(sudo rdmsr -p 32 0x620)"; } > "$OUT_BASE/clock_state.txt"

# Arm E construction classification (gates event 23; device-build=S, two_core(home-kpr)=E)
clearfreeze
sudo bin/host_s_build_state_probe --home-node 0 --keeper-cpu 0 --reps 15 \
     > "$OUT_BASE/e_construct_keeper_s0.txt" 2>&1

# 1) HOST backbone: Arm B (E/M pairs), host Arm A (S-holder writes), Arm C (I twins), Arm E.
#    NOTE the --op-cpu fix on the holder corners.
clearfreeze
HOST="S0.S0_S.S0_R,S0.S0_S.S0_W,S0.S1_S.S0_W,S1.S1_S.S0_W,\
S0.S0_E.S0_R,S0.S0_M.S0_R,S1.S1_E.S1_R,S1.S1_M.S1_R,S0.S0_E.S1_R,S0.S0_M.S1_R,S0.S0_E.S0_W,S0.S0_M.S0_W,\
S0.S0_I.S0_R,S0.S0_I.S0_W,S1.S1_I.S1_R,S1.S1_I.S1_W,S0.S1_I.S1_R,S0.S1_I.S1_W,HDM.S1_I.S1_R,HDM.S1_I.S1_W,\
S0.S0_S.S1_R"
sudo python3 python/experiments/cacheline_latency/cacheline_state_lat_sweep.py --out-dir "$OUT_BASE" \
  --case "$HOST" --op-cpu-s0 4 --op-cpu-s1 36 \
  --cha-bucket 8 --pmon-cha-calib --pmon-reps 20 > "$OUT_BASE/sweep_host.log" 2>&1
# (Arm C I-twins and HDM controls have no holder, so --op-cpu is a harmless no-op there;
#  the E/M/S-holder corners need it. cha-bucket applies to the host-S/two_core corners.)

# 2) DEVICE Arm A: owned-shared = T_inv, S1 host sharer, distinct-agent (FPGA) requester.
clearfreeze
sudo setpci -s 0000:bd:00.1 COMMAND=0x006
DEV="S0.S1_S.CXL_R-shared,S0.S1_S.CXL_R-owned,S1.S1_S.CXL_R-shared,S1.S1_S.CXL_R-owned,S1.S1_S.CXL_W-nc"
sudo python3 python/experiments/cacheline_latency/cacheline_state_lat_sweep.py --out-dir "$OUT_BASE" \
  --case "$DEV" --pmon-cha-calib --pmon-reps 20 > "$OUT_BASE/sweep_dev.log" 2>&1

# 3) Arm E device/evict builds (sweep does not pass --s-construct -> call the binary).
clearfreeze
for SC in device evict; do
  sudo bin/cacheline_state_latency --home S0 --start-node S0 --start-state S \
    --op-node S1 --op R --s-construct "$SC" --pmon-cha-calib --pmon-reps 15 \
    --out-dir "$OUT_BASE/armE_${SC}" > "$OUT_BASE/armE_${SC}.log" 2>&1
done
clearfreeze

# 4) analyse
python3 python/experiments/latency_breakdown/analyze_bucket5.py "$OUT_BASE"
echo "Bucket 5 done -> $OUT_BASE/analysis.md  +  event_status.csv"
