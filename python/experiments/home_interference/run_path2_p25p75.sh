#!/bin/bash
# run_path2_p25p75 — re-take the whole 2 GiB/s campaign behind
# doc/writing/plots/path2_bw_lat_curve/by_path_2gbs/, this time KEEPING THE
# DISTRIBUTIONS, so the ten figures can draw a sample-level p25/p75 I-bar.
#
# WHY A RE-RUN AND NOT A RE-EXTRACTION.  Every run that fed those figures
# summarised thousands of per-sample latencies to five numbers and free()d the
# array (doc/opened_issues/sample_data_discarded.md).  Sample-level p25/p75 was
# never among the five, so it does not exist on disk for ANY historical run and
# cannot be recovered offline.  The sparse-histogram sink landed 2026-08-20 and
# both probes below now go through exp_init(), so a re-run writes
# raw_data/samples.txt and every percentile becomes recomputable.
#
# WHY THE WHOLE SET AND NOT JUST THE ERROR BARS.  Putting p25/p75 from a new
# run onto a p50 from an old one splices two different experiments -- different
# machine state, temperature, prefetcher state, neighbours (ds §7.2).  The p50
# and its I-bar must come from the SAME run, so the ten panels are re-based
# together and the old data_interf2g/ tables are superseded, not patched.
#
# ONE RUN PER ROW, NOT THREE.  h_s1dram and h_hdm were pooled from three legacy
# runs (i2g_ + hold_ + bhold_) because the pre-b920981b probe had no single
# group set covering all seven conditions.  The current HI_ROWS[] probe does,
# so each row is one invocation here and the per-run rename map that
# extract_home_interf_pct.py had to apply no longer applies to this campaign.
#
# ORDER IS CHOSEN FOR MINIMAL RISK EXPOSURE.  The device steps run FIRST and
# take ~20 s each: all five crashes on record happened during or seconds after
# a device_bw_lat probe run (CLAUDE.md, hdm_db_nc_host_reset.md).  Doing them
# first means a host reset costs ten minutes, not the two and a half hours of
# home_interf runs that follow.  d__s1dram (step 2) needs --allow-dimma1-risk
# and is split from d__s0dram (step 1) so it can be skipped or re-decided on
# its own.  NO d__hdm_* run appears here at all: the Host->HDM panel is drawn
# from home_interf rows, so this campaign never touches the refused db row.
#
# Usage:
#   sudo -v && ./python/experiments/home_interference/run_path2_p25p75.sh 0
#   sudo -v && ./python/experiments/home_interference/run_path2_p25p75.sh
#   sudo -v && ./python/experiments/home_interference/run_path2_p25p75.sh 3 4
#
# Step 0 is a PILOT: two ~30 s runs that prove the sink armed and size the
# artifact before the long steps commit disk to it.  It writes to a _pilot_
# directory and is never read by a figure.
set -u
cd "$(dirname "$0")/../../.."
S=$(date +%Y%m%d_%H%M)
L=log/home_interference
D=log/device_bw_lat_interf
mkdir -p $L $D
RUNLOG=$L/path2_p25p75_$S.log
say() { echo "[p2] $(date -Is) $*" | tee -a $RUNLOG; }

WANT=" ${*:-1 2 3 4 5 6} "
want() { case "$WANT" in *" $1 "*) return 0;; *) return 1;; esac; }

# ── the guards ──────────────────────────────────────────────────────────────
# exp_init() REFUSES to arm either sink below 2 GiB free and records
# `off:disk-low`.  A run that lands with no samples is the one outcome that
# wastes the whole campaign, so check before every run, not once at the top.
DISK_FLOOR_KB=$((3 * 1024 * 1024))       # 3 GiB, one above exp_init's floor
disk_ok() {
    local free_kb; free_kb=$(df -Pk . | awk 'NR==2 {print $4}')
    if [ "$free_kb" -lt "$DISK_FLOOR_KB" ]; then
        say "ABORT: only $((free_kb / 1024)) MiB free, floor is $((DISK_FLOOR_KB / 1024)) MiB."
        say "       exp_init would arm no sink and the run would keep no samples."
        exit 1
    fi
}

# The evidence that a run kept its distributions is the FILE, not a manifest
# key: `samples` was being clobbered by dump_opts() in binaries built before
# e5e99c8d, so the key reads as an int on some runs and as "on" on others.
# raw_data/samples.txt either has records or it does not.
check_samples() {
    local d=$1 f=$1/raw_data/samples.txt n
    if [ ! -s "$f" ]; then
        say "  !! $d kept NO samples (no raw_data/samples.txt) -- the point of"
        say "     this campaign is gone for that run.  Stopping."
        exit 1
    fi
    n=$(grep -c '^R ' "$f")
    say "  samples.txt: $n records, $(du -h "$f" | cut -f1)"
    if grep -q '^TRUNCATED' "$f"; then
        say "  !! $d hit the sink byte cap -- records were DROPPED. Stopping."
        exit 1
    fi
}

# ── the queue: flock for scripts that take it, pgrep for the ones that do not ─
LOCK=$L/.rig.lock
exec 9>"$LOCK" || { echo "cannot create $LOCK"; exit 1; }
if ! flock -n 9; then
    say "another run holds $LOCK -- waiting for it"
    flock 9
fi
say "lock acquired (pid $$)"
waited=0
while true; do
    n=$(pgrep -c -f "bin/(device_bw_lat_probe|home_interf_probe|coh_runner|host_bw_lat_probe|host_hdm_bw_lat_probe|tgen_test)" || true)
    [ "${n:-0}" -eq 0 ] && break
    [ $((waited % 300)) -eq 0 ] && say "waiting: $n foreign probe(s) still running"
    sleep 15; waited=$((waited + 15))
done
[ $waited -gt 0 ] && say "rig free after ${waited}s"

say "stamp=$S  steps=$WANT"
say "df: $(df -Ph . | awk 'NR==2 {print $4" free ("$5" used)"}')"
say "rasdaemon before:"; sudo ras-mc-ctl --errors 2>&1 | tee -a $RUNLOG

# The seven conditions the ten figures draw.  NOT `GROUPS` -- that is a bash
# readonly builtin holding the caller's GID array, and assigning to it is
# silently ignored (2026-08-20, cost two run slots).
GRPS=none,unrel_rd,unrel_wr,behind_rd,behind_wr,inwin_rd,inwin_wr
DGRPS="none unrel_rd unrel_wr behind_rd behind_wr inwin_rd inwin_wr"

# The two rate ladders, verbatim from the runs that fed the current figures
# (manifest argv of behind_rd_{shared,nc}_d__s0dram_20260819_0237).  They differ
# because RdCurr saturates near 128 GB/s and nc near 410.
RATES_SHARED=off,2,5,10,20,30,45,60,75,90,100,110,118,124,128,135,150,200,0
RATES_NC=off,5,15,30,60,100,150,200,250,300,340,370,390,410,0

dev_run() {   # dev_run <group> <hint> <row> <interf-cpus> <extra-args...>
    local g=$1 hint=$2 row=$3 icpus=$4; shift 4
    local rates=$RATES_SHARED
    [ "$hint" = nc ] && rates=$RATES_NC
    local d=$D/p2_${g}_${hint}_${row}_$S
    disk_ok
    say "  dev $g/$hint/$row"
    sudo bin/device_bw_lat_probe --row "$row" --hint "$hint" "$@" \
        --rates "$rates" --reps 3 --max-windows 20000 \
        --interf-group "$g" --interf-cpus "$icpus" --interf-target 2.0 \
        --interf-threads 16 --out-dir "$d" > "$d.stdout.log" 2>&1
    say "    rc=$?"; sync
    check_samples "$d"
}

host_run() {  # host_run <row> <victim-cpu> <pressure> <interf> <targets>
    local row=$1 vc=$2 pc=$3 ic=$4 tg=$5
    local d=$L/p2_${row}_$S
    disk_ok
    say "  host $row (victim cpu $vc)"
    sudo bin/home_interf_probe --row "$row" --out-dir "$d" \
        --victim-cpu "$vc" --pressure-cpus "$pc" --interf-cpus "$ic" \
        --victim-targets "$tg" --interf-targets "2" \
        --groups $GRPS --reps 3 > "$d.stdout.log" 2>&1
    say "    rc=$?"; sync
    check_samples "$d"
}

# The two victim ladders, from the manifests of the runs being replaced.
TG_DRAM="0 2 5 10 20 30 40 50 60 70 80 90 100 110 120 130 140"
TG_HDM="0 1 2 4 6 8 10 12 14 16 18"

# ── 0. pilot ────────────────────────────────────────────────────────────────
if want 0; then
    say "0/6 PILOT -- proves the sink arms and sizes the artifact. Not figure data."
    d=$L/_pilot_hi_$S
    disk_ok
    sudo bin/home_interf_probe --row h_s1dram --out-dir "$d" \
        --victim-cpu 36 --pressure-cpus 37-52 --interf-cpus 4-19 \
        --victim-targets "20" --interf-targets "2" \
        --groups none,unrel_rd --reps 1 > "$d.stdout.log" 2>&1
    say "  home_interf rc=$?"; sync; check_samples "$d"
    d=$D/_pilot_dev_$S
    sudo bin/device_bw_lat_probe --row d__s0dram --hint shared \
        --rates off,30,100,0 --reps 1 --max-windows 20000 \
        --interf-group unrel_rd --interf-cpus 4-19 --interf-target 2.0 \
        --interf-threads 16 --out-dir "$d" > "$d.stdout.log" 2>&1
    say "  device rc=$?"; sync; check_samples "$d"
    say "  PILOT OK -- scale the sizes above by 119 cells (host) / 57 cells (device)"
fi

# ── 1. device -> S0 DRAM (Inter-C/D panel).  No risk gate on this row. ──────
if want 1; then
    say "1/6 device d__s0dram, 7 groups x 2 hints = 14 runs"
    for g in $DGRPS; do
        dev_run "$g" shared d__s0dram 4-19
        dev_run "$g" nc     d__s0dram 4-19
    done
fi

# ── 2. device -> S1 DRAM (Inter-D panel).  DIMMA1 GATE. ─────────────────────
# --allow-dimma1-risk is required since 2026-08-18.  The user re-enabled this
# row on 2026-08-19 for boots that have never run d__hdm_db (CLAUDE.md); the
# caller is expected to have checked that this boot is db-free.
if want 2; then
    say "2/6 device d__s1dram, 14 runs -- DIMMA1 gate, --allow-dimma1-risk"
    for g in $DGRPS; do
        dev_run "$g" shared d__s1dram 36-51 --allow-dimma1-risk
        dev_run "$g" nc     d__s1dram 36-51 --allow-dimma1-risk
    done
fi

# ── 3-6. the four host rows.  ~35 min each; these are the campaign's cost. ───
want 3 && say "3/6 h_s1dram   (Intra-C:   S1 core -> S1 DRAM)"
want 3 && host_run h_s1dram     36 37-52 4-19  "$TG_DRAM"

want 4 && say "4/6 h_s0dram_far (Inter-C: S1 core -> S0 DRAM)"
want 4 && host_run h_s0dram_far 36 37-52 4-19  "$TG_DRAM"

want 5 && say "5/6 h_hdm      (Host->HDM near: S1 core -> HDM)"
want 5 && host_run h_hdm        36 37-52 4-19  "$TG_HDM"

want 6 && say "6/6 h_hdm_far  (Host->HDM far:  S0 core -> HDM)"
want 6 && host_run h_hdm_far     4  5-20 36-51 "$TG_HDM"

# Only this run's own directories.  A blanket `chown -R $L $D` would walk every
# historical run in two 57 GB trees, including ones another session is writing.
sudo chown -R "$USER:$USER" $L/*_$S $L/*_$S.* $D/*_$S $D/*_$S.* 2>/dev/null
sync
say "ALL DONE stamp=$S"
say "df: $(df -Ph . | awk 'NR==2 {print $4" free ("$5" used)"}')"
say "rasdaemon after:"; sudo ras-mc-ctl --errors 2>&1 | tee -a $RUNLOG
