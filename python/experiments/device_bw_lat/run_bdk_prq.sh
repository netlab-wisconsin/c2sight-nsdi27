#!/bin/bash
# run_bdk_prq — the device half of the path2 no-interference breakdown
# (doc/specs/2026-08-20-path2-breakdown-none-plan.zh.md, Tasks 2-4).
#
#   ./run_bdk_prq.sh smoke   one run: d__s0dram nc, rates off,0, 1 rep, --cha-group prq.
#                            Decides branch A/B (plan s0.4). Does NOT touch DIMMA1.
#   ./run_bdk_prq.sh full    four runs: {d__s0dram,d__s1dram} x {nc,shared}, rates off,0,
#                            3 reps, --cha-group prq. s0dram first, s1dram last.
#
# WHY prq AND NOT torq: the torq group programs two TOR_OCCUPANCY events (ctr0-only)
# in one group; slot 2 (IO) aliases onto slot 0 (IA). prq has TOR_OCCUPANCY.IO in
# slot 0 — the only correct pairing with TOR_INSERTS.PRQ_NON_IOSF. See
# doc/opened_issues/device_bw_lat/README.md "Three PMON findings".
set -u
cd "$(dirname "$0")/../../.."
MODE=${1:-}
[ "$MODE" = smoke ] || [ "$MODE" = full ] || { echo "usage: $0 smoke|full"; exit 2; }
S=$(date +%Y%m%d_%H%M)
OUT=log/device_bw_lat
sudo mkdir -p "$OUT"; sudo chown "$USER:$USER" "$OUT"
LOG=$OUT/bdk_prq_${MODE}_$S.log
say() { echo "[bdk_prq] $(date -Is) $*" | tee -a "$LOG"; }
die() { say "ABORT: $*"; sync; exit 1; }

# ── nobody else on the box (match on comm, never on argv) ────────────────────
busy=$(ps -eo comm= | grep -E '^(device_bw_lat_p|home_interf_pro|host_bw_lat_pro|host_hdm_bw_lat|bw_run|coh_runner|tgen_test)' || true)
[ -z "$busy" ] || die "another probe is running: $busy"
# ── db-free boot: a COMPLETED d__hdm_db run poisons the boot. A non-empty
#    result.csv under *hdm_db* written since this boot is the raw signal, but
#    a --dry-run ALSO writes a non-empty result.csv (exp.c's dry-run path still
#    runs plat_report_csv_header()) — its manifest.json carries "dry_run": true,
#    so exclude those. A refused run leaves a 0-byte result.csv (filtered by
#    -size +0 already); a crashed run with no manifest.json still counts as
#    exposure.
db=""
while IFS= read -r -d '' csv; do
    m="$(dirname -- "$csv")/manifest.json"
    if [ -f "$m" ] && grep -q '"dry_run"[[:space:]]*:[[:space:]]*true' "$m"; then
        continue   # dry-run leftovers are not exposure
    fi
    db="${db:+$db }$csv"
done < <(find log -path '*hdm_db*' -name result.csv -size +0 -newermt "$(uptime -s)" -print0 2>/dev/null)
[ -z "$db" ] || die "this boot has completed a d__hdm_db run ($db); reboot before any d__s1dram work"
say "rasdaemon before:"; sudo ras-mc-ctl --errors 2>&1 | tee -a "$LOG"
sudo setpci -s 0000:bd:00.1 COMMAND=0x006

run() {  # row hint reps
    local row=$1 hint=$2 reps=$3 extra=""
    [ "$row" = d__s1dram ] && extra="--allow-dimma1-risk"
    local d="$OUT/bdk_prq_${MODE}_${hint}_${row}_$S"
    say "run $row $hint reps=$reps"
    sudo bin/device_bw_lat_probe --row "$row" --hint "$hint" $extra \
        --rates off,0 --reps "$reps" --max-windows 20000 \
        --cha-group prq --interf-group none --out-dir "$d" > "$d.stdout.log" 2>&1
    local rc=$? n=0
    [ -f "$d/result.csv" ] && n=$(($(wc -l < "$d/result.csv") - 1))
    say "  rc=$rc rows=$n"
    sync
    [ $rc -eq 0 ] && [ "$n" -ge $((2 * reps)) ] || die "$row $hint failed (rc=$rc rows=$n), see $d.stdout.log"
}

if [ "$MODE" = smoke ]; then
    run d__s0dram nc 1
else
    # ── d__s1dram needs a 1 GiB hugepage on node 1 (run_nc_s1dram.sh precondition 3)
    HP=/sys/devices/system/node/node1/hugepages/hugepages-1048576kB/nr_hugepages
    have=$(cat $HP)
    [ "$have" -ge 2 ] || { echo 2 | sudo tee $HP > /dev/null; have=$(cat $HP); }
    say "node1 1G hugepages = $have"
    [ "$have" -ge 1 ] || die "cannot reserve a 1 GiB hugepage on node 1 (fragmentation); reboot with hugepagesz=1G"
    run d__s0dram nc 3
    run d__s0dram shared 3
    run d__s1dram nc 3
    run d__s1dram shared 3
fi
sudo chown -R "$USER:$USER" "$OUT"/bdk_prq_${MODE}_*_$S* 2>/dev/null
say "rasdaemon after:"; sudo ras-mc-ctl --errors 2>&1 | tee -a "$LOG"
say "0x1a4 now: $(sudo rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')"
say "DONE stamp=$S"
