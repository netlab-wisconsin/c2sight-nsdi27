#!/bin/bash
# Device-victim bw-lat sweeps, one run per (row, hint, interference group).
#
# Lives IN THE REPO, not /tmp: the 2026-08-18 22:53 DIMMA1 reset ate the /tmp
# copy of this script along with every file written in the last ~30 s (page
# cache). Same reason for the `sync` after every run: a crash may kill the run
# in flight, but it must never un-write the runs already finished.
#
# One process per combination on purpose: analyze.py groups by rate only, so a
# second axis inside one run would be silently averaged away.
# Re-runnable: a combination whose result.csv already has data rows is skipped.
set -u
cd "$(dirname "$0")/../../.."
S=$(date +%Y%m%d_%H%M)
OUT=log/device_bw_lat_interf
mkdir -p $OUT

# Ladders copied EXACTLY from the frozen no-interference summaries, so the
# interference curves land on the same x points as the template's.
R_SHARED_DRAM="off,2,5,10,20,30,45,60,75,90,100,110,118,124,128,135,150,200,0"
R_SHARED_HDM="off,5,10,25,50,75,100,130,160,190,220,235,250,260,270,290,330,0"
R_NC="off,5,15,30,60,100,150,200,250,300,340,370,390,410,0"

# NOT "GROUPS": bash's GROUPS is the special user-group array and silently
# ignores assignment -- that bug launched 12 runs named "1006" on 2026-08-18.
IGRPS="none unrel_rd unrel_wr behind_rd behind_wr inwin_rd inwin_wr"

done_already() {  # tag -> 0 if a complete result exists
    local d
    for d in $OUT/${1}_*/; do
        [ -f "$d/result.csv" ] || continue
        [ "$(sudo wc -l < "$d/result.csv")" -gt 40 ] && return 0
    done
    return 1
}

run_one() {  # row hint rates icpus grp
    local row=$1 hint=$2 rates=$3 icpus=$4 grp=$5
    local tag="${grp}_${hint}_${row}"
    if done_already "$tag"; then echo "[dev] $(date -Is) SKIP $tag (already complete)"; return 0; fi
    local d="$OUT/${tag}_$S"
    echo "[dev] $(date -Is) $tag"
    sudo bin/device_bw_lat_probe --row $row --hint $hint --rates "$rates" \
        --reps 3 --max-windows 20000 \
        --interf-group $grp --interf-cpus $icpus --interf-target 2.0 \
        --interf-threads 16 --out-dir "$d" > "$d.stdout.log" 2>&1
    local rc=$?
    sync    # a later crash must not un-write this run
    echo "[dev]   rc=$rc -> $d"
}

# Smoke gate: a broken interferer path should cost 30 s to find, not 25 min.
if ! done_already smoke_inwin; then
    echo "[dev] $(date -Is) SMOKE inwin_rd on d__hdm_hb"
    sudo bin/device_bw_lat_probe --row d__hdm_hb --hint shared --rates "off,50,0" \
        --reps 1 --max-windows 20000 \
        --interf-group inwin_rd --interf-cpus 36-51 --interf-target 2.0 \
        --interf-threads 16 --out-dir "$OUT/smoke_inwin_$S" > "$OUT/smoke_inwin_$S.stdout.log" 2>&1
    rc=$?; sync
    echo "[dev]   smoke rc=$rc"
    sudo tail -4 "$OUT/smoke_inwin_$S.stdout.log"
    if [ $rc -ne 0 ]; then echo "[dev] SMOKE FAILED -- not running the sweeps"; exit 1; fi
    ibw=$(sudo python3 -c "
import csv,sys
rows=list(csv.DictReader(open(sys.argv[1])))
print(max(float(r['interf_achieved_gib_s']) for r in rows) if rows else 0.0)
" "$OUT/smoke_inwin_$S/result.csv")
    echo "[dev]   smoke max interf_achieved_gib_s = $ibw"
    awk -v v="$ibw" 'BEGIN{ if (v+0 < 1.0) exit 1 }' || { echo "[dev] SMOKE: interferer under 1 GiB/s -- aborting"; exit 1; }
fi

# Interferer sits on the socket topologically local to the home:
# socket 0 for node-0 DRAM, socket 1 for HDM (which hangs off it).
# The ENTIRE d__hdm_db row is out of this loop, both hints. Its scoreboard as
# of 2026-08-19 02:17:56: four host resets in ~10 runs (~40% per run), hint
# and interferer both irrelevant -- crash 6 died in db+shared with a
# behind_rd pool while the SAME command had passed twice minutes earlier in
# this very batch. The probe refuses the row too; this skip is so the
# campaign does not even ask. Panels 2 and 3 therefore carry a stated hole in
# the HDM-device-bias curve until the debugging session settles the row
# (doc/opened_issues/hdm_db_nc_host_reset.md). The three db+shared runs
# already banked (none/unrel_rd/unrel_wr) stay -- taken before crash 6 drew
# the line.
# TWO PASSES, HDM FIRST. The HDM rows are what the figures need most and what
# the user asked for first; putting them ahead of the DRAM rows means a crash
# mid-campaign costs the less-wanted half, not the more-wanted one.
echo "[dev] ===== pass 1: HDM rows (hb only -- db is the host-killer) ====="
for grp in $IGRPS; do
    run_one d__hdm_hb shared "$R_SHARED_HDM"  36-51 $grp
    run_one d__hdm_hb nc     "$R_NC"          36-51 $grp
    echo "[dev] SKIP ${grp}_*_d__hdm_db -- host-killer row, see doc/opened_issues/hdm_db_nc_host_reset.md"
done

echo "[dev] ===== pass 2: node-0 DRAM rows ====="
for grp in $IGRPS; do
    run_one d__s0dram shared "$R_SHARED_DRAM" 4-19  $grp
    run_one d__s0dram nc     "$R_NC"          4-19  $grp
done

sudo chown -R $USER:$USER $OUT
sync
echo "[dev] $(date -Is) ALL DONE stamp=$S"
