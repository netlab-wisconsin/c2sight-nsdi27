#!/bin/bash
# run_cxlcm_port — ds §11: is the host's CXL-port packing buffer the queue?
# Wraps one device_bw_lat_probe run per condition in `perf stat -a -I 10 -x ";"`
# on the uncore_cxlcm box, then reduces with cxlcm_port.py.
# Design: doc/specs/done/2026-08-21-device-bw-lat-admission-split-ds.zh.md §11.
# Usage: sudo -v && ./python/experiments/device_bw_lat/run_cxlcm_port.sh
set -u
cd "$(dirname "$0")/../../.."
S=$(date +%Y%m%d_%H%M)
D=log/device_bw_lat_adm/cxlcm_$S
mkdir -p $D
LOG=$D/run.log
say() { echo "[cxlcm] $(date -Is) $*" | tee -a $LOG; }
IV=10
busy=$(ps -eo comm= | grep -E '^(device_bw_lat_p|home_interf_pro|host_bw_lat_pro|host_hdm_bw_lat|bw_run|coh_runner|tgen_test)')
[ -z "$busy" ] || { say "ABORT: another probe is running: $busy"; exit 1; }
sudo setpci -s 0000:bd:00.1 COMMAND=0x006
say "msr 0x1a4 before: $(sudo rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')"

EV_REQ="-e uncore_cxlcm/event=0x1,umask=0x1/ -e uncore_cxlcm/event=0x41,umask=0x1/ -e uncore_cxlcm/event=0x42,umask=0x1/ -e uncore_cxlcm/event=0x52,umask=0x1/"
EV_RSP="-e uncore_cxlcm/event=0x1,umask=0x1/ -e uncore_cxlcm/event=0x41,umask=0x1/ -e uncore_cxlcm/event=0x42,umask=0x2/ -e uncore_cxlcm/event=0x52,umask=0x2/ -e uncore_cxlcm/event=0x42,umask=0x4/"

probe() {  # row hint rates extra
    sudo bin/device_bw_lat_probe --row $1 --hint $2 --allow-dimma1-risk --rates "$3" --reps 3 \
        --max-windows 20000 --interf-group none $4 --out-dir "$5"
}
cond() {  # tag row hint rates evset umask_set
    local tag=$1 row=$2 hint=$3 rates=$4 evset=$5 us=$6
    local d="$D/${tag}_${row}"
    busy=$(ps -eo comm= | grep -E '^(device_bw_lat_p|home_interf_pro|host_bw_lat_pro|host_hdm_bw_lat|bw_run|coh_runner|tgen_test)')
    [ -z "$busy" ] || { say "ABORT: another probe is running: $busy"; exit 1; }
    say "cond $tag $row hint=$hint rates=$rates perf=$evset"
    sudo perf stat -a -I $IV -x ";" $evset -o "$d.perf.csv" -- \
        bin/device_bw_lat_probe --row $row --hint $hint --allow-dimma1-risk --rates "$rates" --reps 3 \
        --max-windows 20000 --interf-group none --out-dir "$d" > "$d.stdout.log" 2>&1
    local rc=$?
    say "  rc=$rc rows=$(( $(wc -l < "$d/result.csv" 2>/dev/null || echo 1) - 1 ))"
    [ $rc -eq 0 ] || { say "ABORT: probe rc=$rc, see $d.stdout.log"; exit 1; }
    python3 python/experiments/device_bw_lat/cxlcm_port.py --perf "$d.perf.csv" --result "$d/result.csv" \
        --interval-ms $IV --umask-set $us --label "${tag}_${row}" > "$d.metrics.json"
    python3 -c "import json;d=json.load(open('$d.metrics.json'));print('  ', {k:(round(d[k],4) if isinstance(d[k],float) else d[k]) for k in ('n_in_cell','ne_frac','full_frac','ne_per_insert','inserts_per_s','achieved_mops_median','recon','ne_data_frac') if k in d})" | tee -a $LOG
    sync
}
for row in d__s0dram d__s1dram; do
    cond C1_shared_unpaced $row shared 0   "$EV_REQ" req
    cond C2_shared_105     $row shared 105 "$EV_REQ" req
    cond C3_nc_unpaced     $row nc     0   "$EV_REQ" req
    cond C4_shared_unpaced_rsp $row shared 0 "$EV_RSP" rsp
done
# C5: CHA prq group, no perf (the CHA sampler freezes the uncore).
for row in d__s0dram d__s1dram; do
    d="$D/C5_prq_$row"
    say "cond C5_prq $row shared rates=105,0 --cha-group prq"
    probe $row shared "105,0" "--cha-group prq" "$d" > "$d.stdout.log" 2>&1
    say "  rc=$? rows=$(( $(wc -l < "$d/result.csv" 2>/dev/null || echo 1) - 1 ))"
done
sudo chown -R $USER:$USER $D
say "msr 0x1a4 after:  $(sudo rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')"
say "uncore 0x620 after: $(sudo rdmsr -p 0 0x620)"
say "DONE $D"
