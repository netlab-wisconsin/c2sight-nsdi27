#!/bin/bash
# Standalone d__s1dram non-cacheable control with a mandatory baseline check.
# The first group must complete and produce at least 40 data rows.
# The probe requires explicit acceptance of the DIMMA1 risk.
#
# WHAT IT RUNS.  Seven groups -- the no-interferer baseline plus the six the
# figures draw -- at the set's 2 GiB/s interferer rung, on the nc rate ladder
# the other two nc rows already use (so the three nc curves are comparable).
# behind_*/inwin_* are the CURRENT hi_plan.c names and mean TOUCH-AND-HOLD;
# the older scripts' bhold_*/hold_* spellings no longer parse.
#
# PRECONDITIONS -- all four, or do not start:
#   1. Nobody else is on the box.  This probe's victim is the FPGA reading host
#      DRAM node 1; a co-running memory workload contaminates every cell.
#   2. This boot has never issued device-bias traffic (d__hdm_db).  The probe
#      refuses that row outright now, but check the journal: a refused
#      invocation is fine, a completed one is not.
#   3. Node 1 has 1 GiB hugepages.  The row's manifest says
#      page-bytes = 1G / min_contig_bytes = 1 GiB; with nr_hugepages = 0 the
#      allocation fails.  Reserved here, and CHECKED -- 1G pages on a box that
#      has been up for a day often cannot be reserved at all.
#   4. rasdaemon is clean before AND after.
#
# Usage:  sudo -v && ./python/experiments/device_bw_lat/run_nc_s1dram.sh
set -u
cd "$(dirname "$0")/../../.."
S=$(date +%Y%m%d_%H%M)
D=log/device_bw_lat_interf
LOG=$D/nc_s1dram_$S.log
mkdir -p $D
say() { echo "[nc_s1dram] $(date -Is) $*" | tee -a $LOG; }

# ── precondition 3: 1 GiB hugepages on node 1 ────────────────────────────────
HP=/sys/devices/system/node/node1/hugepages/hugepages-1048576kB/nr_hugepages
have=$(cat $HP)
if [ "$have" -lt 2 ]; then
    say "node1 1G hugepages = $have, asking for 2"
    echo 2 | sudo tee $HP > /dev/null
    have=$(cat $HP)
fi
say "node1 1G hugepages = $have"
if [ "$have" -lt 1 ]; then
    say "ABORT: cannot reserve a 1 GiB hugepage on node 1 (fragmentation)."
    say "       The d__s1dram row needs min_contig_bytes = 1 GiB. Reboot with"
    say "       hugepagesz=1G hugepages=N, or drop caches and retry."
    exit 1
fi

R_NC="off,5,15,30,60,100,150,200,250,300,340,370,390,410,0"
ICPUS=36-51          # socket 1, matching every other d__s1dram run

run() {  # group
    local grp=$1
    local d="$D/${grp}_nc_d__s1dram_$S"
    local extra=""
    [ "$grp" = none ] || extra="--interf-cpus $ICPUS --interf-target 2.0 --interf-threads 16"
    say "run $grp"
    sudo bin/device_bw_lat_probe --row d__s1dram --hint nc --allow-dimma1-risk \
        --rates "$R_NC" --reps 3 --max-windows 20000 \
        --interf-group $grp $extra --out-dir "$d" > "$d.stdout.log" 2>&1
    local rc=$?
    local n=0
    [ -f "$d/result.csv" ] && n=$(($(wc -l < "$d/result.csv") - 1))
    say "  $grp rc=$rc rows=$n"
    sync
    # THE FIRST GROUP IS A CANARY.  If `none` cannot allocate or produces no
    # rows, the other six will fail the same way -- stop instead of burning
    # six more runs of a row that has a host-reset history.
    if [ "$grp" = none ] && { [ $rc -ne 0 ] || [ "$n" -lt 40 ]; }; then
        say "ABORT: canary group `none` failed (rc=$rc rows=$n). See $d.stdout.log"
        exit 1
    fi
}

say "START stamp=$S  row=d__s1dram hint=nc  interferer 2 GiB/s on cpus $ICPUS"
for grp in none unrel_rd unrel_wr behind_rd behind_wr inwin_rd inwin_wr; do
    run $grp
done
sudo chown -R $USER:$USER $D
sync
say "ALL DONE stamp=$S"
say "rasdaemon after:"; sudo ras-mc-ctl --errors 2>&1 | tee -a $LOG
