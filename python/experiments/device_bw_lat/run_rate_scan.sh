#!/bin/bash
# The interferer-rate axis scan for the canonical family (unrel_rd + the
# hold-semantics behind_/inwin_ groups). db stays paused; every run syncs
# before the next starts.
#
#   ./run_rate_scan.sh            # the original pair, 1 and 4 GiB/s
#   ./run_rate_scan.sh 8          # one more rung
#   ./run_rate_scan.sh "1 2 4 8"  # anything
#
# The rungs are given in GiB/s and drive BOTH halves: the host ladders get
# them as --interf-targets, the device runs get one run per rung. 2 GiB/s
# already exists from the hold/bhold campaign (2026-08-19 04:19-05:53), so
# asking for it again would re-measure, not extend.
#
# For the hold groups the rung is ISSUE volume, and what it scans is the
# conflict duty factor ~1-e^(-R/V): rung 1 spans ~81%..38% along the DRAM
# ladder, rung 4 spans ~100%..85%, and above that the coverage is saturated
# and the rung is only adding memory traffic.
#
# The run tag carries the rungs, so two campaigns never collide:
#   host   $L/scan<rungs>_h_<row>_<stamp>/
#   device $D/<type>_t<rung>_<hint>_<row>_<stamp>/
set -u
cd "$(dirname "$0")/../../.."
RUNGS="${1:-1 4}"
TAG=$(echo $RUNGS | tr -d ' .')      # "1 4" -> "14", "8" -> "8"
S=$(date +%Y%m%d_%H%M)
L=log/home_interference
D=log/device_bw_lat_interf
G="unrel_rd,behind_rd,behind_wr,inwin_rd,inwin_wr"
say() { echo "[scan] $(date -Is) $*"; }

say "host ladders, rungs $RUNGS, groups $G"
sudo bin/home_interf_probe --row h_s0dram --out-dir $L/scan${TAG}_h_s0dram_$S \
    --victim-cpu 4 --pressure-cpus 5-20 --interf-cpus 36-51 \
    --victim-targets "0 2 5 10 20 30 40 50 60 70 80 90 100 110 120 130 140" \
    --interf-targets "$RUNGS" --groups "$G" --reps 3 \
    > $L/scan${TAG}_h_s0dram_$S.stdout.log 2>&1
say "h_s0dram rc=$?"; sync
sudo bin/home_interf_probe --row h_s1dram --out-dir $L/scan${TAG}_h_s1dram_$S \
    --victim-cpu 36 --pressure-cpus 37-52 --interf-cpus 4-19 \
    --victim-targets "0 2 5 10 20 30 40 50 60 70 80 90 100 110 120 130 140" \
    --interf-targets "$RUNGS" --groups "$G" --reps 3 \
    > $L/scan${TAG}_h_s1dram_$S.stdout.log 2>&1
say "h_s1dram rc=$?"; sync
sudo bin/home_interf_probe --row h_hdm --out-dir $L/scan${TAG}_h_hdm_$S \
    --victim-cpu 36 --pressure-cpus 37-52 --interf-cpus 4-19 \
    --victim-targets "0 1 2 4 6 8 10 12 14 16 18" \
    --interf-targets "$RUNGS" --groups "$G" --reps 3 \
    > $L/scan${TAG}_h_hdm_$S.stdout.log 2>&1
say "h_hdm rc=$?"; sync

R_SHARED_DRAM="off,2,5,10,20,30,45,60,75,90,100,110,118,124,128,135,150,200,0"
R_SHARED_HDM="off,5,10,25,50,75,100,130,160,190,220,235,250,260,270,290,330,0"
R_NC="off,5,15,30,60,100,150,200,250,300,340,370,390,410,0"
run_dev() {  # rung row hint rates icpus grp [extra...]
    local T=$1 row=$2 hint=$3 rates=$4 icpus=$5 grp=$6; shift 6
    local tag="${grp}_t${T}_${hint}_${row}"
    for old in $D/${tag}_*/result.csv; do
        [ -f "$old" ] && [ "$(wc -l < "$old")" -gt 40 ] && { say "SKIP $tag"; return 0; }
    done
    local d="$D/${tag}_$S"
    say "dev $tag"
    sudo bin/device_bw_lat_probe --row $row --hint $hint --rates "$rates" \
        --reps 3 --max-windows 20000 \
        --interf-group $grp --interf-cpus $icpus --interf-target $T.0 \
        --interf-threads 16 "$@" --out-dir "$d" > "$d.stdout.log" 2>&1
    say "  rc=$?"; sync
}
for T in $RUNGS; do
  for grp in unrel_rd behind_rd behind_wr inwin_rd inwin_wr; do
    run_dev $T d__hdm_hb shared "$R_SHARED_HDM"  36-51 $grp
    run_dev $T d__hdm_hb nc     "$R_NC"          36-51 $grp
    run_dev $T d__s0dram shared "$R_SHARED_DRAM" 4-19  $grp
    run_dev $T d__s0dram nc     "$R_NC"          4-19  $grp
    run_dev $T d__s1dram shared "$R_SHARED_DRAM" 36-51 $grp --allow-dimma1-risk
  done
done
sudo chown -R $USER:$USER $L $D
sync
say "ALL DONE stamp=$S"
