#!/bin/bash
# run_adm_split — the admission split: 2 rows x {stream_hint} x {victim_hint}.
# Design: doc/specs/done/2026-08-21-device-bw-lat-admission-split-ds.zh.md §4, §9.
#
# Usage:
#   sudo -v && ./python/experiments/device_bw_lat/run_adm_split.sh smoke   # 1 cell pair, d__s0dram shared/shared
#   sudo -v && ./python/experiments/device_bw_lat/run_adm_split.sh         # the 8 runs + reduction
set -u
cd "$(dirname "$0")/../../.."
S=$(date +%Y%m%d_%H%M)
D=log/device_bw_lat_adm
LOG=$D/adm_split_$S.log
mkdir -p $D
say() { echo "[adm_split] $(date -Is) $*" | tee -a $LOG; }

# ── preconditions (ds §9) ───────────────────────────────────────────────────
busy=$(ps -eo comm= | grep -E '^(device_bw_lat_p|home_interf_pro|host_bw_lat_pro|host_hdm_bw_lat|bw_run|coh_runner|tgen_test)')
if [ -n "$busy" ]; then say "ABORT: another probe is running: $busy"; exit 1; fi
sudo setpci -s 0000:bd:00.1 COMMAND=0x006
say "msr 0x1a4 before: $(sudo rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')"
HP=/sys/devices/system/node/node1/hugepages/hugepages-1048576kB/nr_hugepages
if [ "$(cat $HP)" -lt 1 ]; then
    echo 2 | sudo tee $HP > /dev/null
    [ "$(cat $HP)" -ge 1 ] || { say "ABORT: no 1 GiB hugepage on node 1 (d__s1dram needs one)"; exit 1; }
fi
say "node1 1G hugepages = $(cat $HP)"

R_SHARED="off,60,105,125,0"
R_NC="off,200,300,390,0"

run() {  # row stream_hint victim_hint rates reps
    local row=$1 sh=$2 vh=$3 rates=$4 reps=$5
    case $row in d__s0dram|d__s1dram) ;; *) say "ABORT: row $row not in the whitelist"; exit 1;; esac
    local d="$D/adm_${sh}_${vh}_${row}_$S"
    say "run $row stream=$sh victim=$vh rates=$rates reps=$reps"
    sudo bin/device_bw_lat_probe --row $row --hint $sh --victim-hint $vh --allow-dimma1-risk \
        --rates "$rates" --reps $reps --max-windows 20000 --interf-group none \
        --out-dir "$d" > "$d.stdout.log" 2>&1
    local rc=$?
    local n=0
    [ -f "$d/result.csv" ] && n=$(($(wc -l < "$d/result.csv") - 1))
    say "  rc=$rc rows=$n"
    sync
    [ $rc -eq 0 ] || { say "ABORT: probe rc=$rc, see $d.stdout.log"; exit 1; }
    RUNS+=("$d")
}

RUNS=()
if [ "${1:-}" = smoke ]; then
    run d__s0dram shared shared "off,0" 1
    run d__s0dram shared nc     "off,0" 1     # the one genuinely new device-side path: two hints on two ports
else
    for row in d__s0dram d__s1dram; do
        run $row shared shared "$R_SHARED" 3
        run $row shared nc     "$R_SHARED" 3
        run $row nc     nc     "$R_NC"     3
        run $row nc     shared "$R_NC"     3
    done
fi

sudo chown -R $USER:$USER $D
say "msr 0x1a4 after:  $(sudo rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')"
say "uncore 0x620 after: $(sudo rdmsr -p 0 0x620)"
python3 python/experiments/device_bw_lat/adm_split.py "${RUNS[@]}" --out "$D/summary_$S" | tee -a $LOG
say "ALL DONE stamp=$S  summary=$D/summary_$S"
