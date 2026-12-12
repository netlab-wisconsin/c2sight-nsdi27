#!/bin/bash
# run_far_rows — the three curves the path2 figure set is still missing, in one
# queued batch.
#
# WHAT IS MISSING AND WHY.  home_interf_probe's original rows all keep the home
# LOCAL to the victim (ds §5: "victim + pressure on the victim socket,
# interferer on the other one"), so the 2 GiB/s campaign produced h_s1dram
# (s1 -> s1 DRAM) and h_s0dram (s0 -> s0 DRAM) -- two Intra-C curves and no
# cross-socket one -- and h_hdm only from the near socket.  The figure set's
# Inter-C panel and the far half of its Host->HDM panel therefore had no
# source.  The two `_far` rows added to HI_ROWS on 2026-08-20 are exactly those
# topologies.  The third run closes the last device gap: the `Dev c` curve
# under an unrelated WRITE interferer on d__s1dram, which the fixed five-line
# device loop of every earlier campaign script never took.
#
# QUEUEING.  Another session may hold the rig.  This script takes an exclusive
# flock AND waits for any foreign probe process to exit before the first run --
# the lock only serialises scripts that take it, the ps check catches the ones
# that do not.  The lock is held on fd 9 for the life of the script, so the
# kernel releases it however this exits, including SIGKILL.
#
# GROUPS.  All seven the figures draw, in one invocation per row.
# behind_*/inwin_* are the CURRENT hi_plan.c names and mean TOUCH-AND-HOLD.
#
# Usage:  sudo -v && ./python/experiments/home_interference/run_far_rows.sh
set -u
cd "$(dirname "$0")/../../.."
S=$(date +%Y%m%d_%H%M)
L=log/home_interference
D=log/device_bw_lat_interf
mkdir -p $L $D
RUNLOG=$L/far_rows_$S.log
say() { echo "[far] $(date -Is) $*" | tee -a $RUNLOG; }
# Which steps to run: all three by default, or the ones named on the command
# line ("./run_far_rows.sh 1 2").  A rerun after a partial failure must not
# repeat the runs that already landed -- each one is a privileged run on a row
# with a host-reset history.
WANT=" ${*:-1 2 3} "
want() { case "$WANT" in *" $1 "*) return 0;; *) return 1;; esac; }

LOCK=$L/.rig.lock
exec 9>"$LOCK" || { echo "cannot create $LOCK"; exit 1; }
if ! flock -n 9; then
    say "another run holds $LOCK -- waiting for it"
    flock 9
fi
say "lock acquired (pid $$)"

# The ps half of the queue: a probe started without the lock is still a probe.
waited=0
while true; do
    n=$(pgrep -c -f "bin/(device_bw_lat_probe|home_interf_probe|coh_runner|host_bw_lat_probe|host_hdm_bw_lat_probe|tgen_test)" || true)
    [ "${n:-0}" -eq 0 ] && break
    [ $((waited % 300)) -eq 0 ] && say "waiting: $n foreign probe(s) still running"
    sleep 15; waited=$((waited + 15))
done
[ $waited -gt 0 ] && say "rig free after ${waited}s"

say "rasdaemon before:"; sudo ras-mc-ctl --errors 2>&1 | tee -a $RUNLOG

# NOT `GROUPS` -- that is a bash READONLY builtin holding the caller's GID
# array.  `GROUPS=none,...` is silently ignored and `$GROUPS` then expands to a
# number, so the probe got `--groups 1006` and refused with "unknown group"
# while the script looked correct (2026-08-20, cost two run slots).
GRPS=none,unrel_rd,unrel_wr,behind_rd,behind_wr,inwin_rd,inwin_wr

# ── 1. Inter-C: S1 core -> S0 DRAM ──────────────────────────────────────────
want 1 && say "1/3 h_s0dram_far (Inter-C: victim s1, home node 0)"
if want 1; then
    sudo bin/home_interf_probe --row h_s0dram_far --out-dir $L/far_h_s0dram_$S \
        --victim-cpu 36 --pressure-cpus 37-52 --interf-cpus 4-19 \
        --victim-targets "0 2 5 10 20 30 40 50 60 70 80 90 100 110 120 130 140" \
        --interf-targets "2" --groups $GRPS --reps 3 \
        > $L/far_h_s0dram_$S.stdout.log 2>&1
    say "  rc=$?"; sync
fi

# ── 2. Host->HDM, far socket: S0 core -> HDM ────────────────────────────────
want 2 && say "2/3 h_hdm_far (victim s0, home = device HDM)"
if want 2; then
    sudo bin/home_interf_probe --row h_hdm_far --out-dir $L/far_h_hdm_$S \
        --victim-cpu 4 --pressure-cpus 5-20 --interf-cpus 36-51 \
        --victim-targets "0 1 2 4 6 8 10 12 14 16 18" \
        --interf-targets "2" --groups $GRPS --reps 3 \
        > $L/far_h_hdm_$S.stdout.log 2>&1
    say "  rc=$?"; sync
fi

# ── 3. the last device gap: Dev c under an unrelated WRITE interferer ───────
want 3 && say "3/3 unrel_wr shared d__s1dram"
if want 3; then
    d=$D/unrel_wr_shared_d__s1dram_$S
    sudo bin/device_bw_lat_probe --row d__s1dram --hint shared --allow-dimma1-risk \
        --rates "off,2,5,10,20,30,45,60,75,90,100,110,118,124,128,135,150,200,0" \
        --reps 3 --max-windows 20000 \
        --interf-group unrel_wr --interf-cpus 36-51 --interf-target 2.0 \
        --interf-threads 16 --out-dir "$d" > "$d.stdout.log" 2>&1
    say "  rc=$?"; sync
fi

sudo chown -R $USER:$USER $L $D
sync
say "ALL DONE stamp=$S"
say "rasdaemon after:"; sudo ras-mc-ctl --errors 2>&1 | tee -a $RUNLOG
