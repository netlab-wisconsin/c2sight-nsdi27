#!/bin/bash
# decomp1 — the device->HDM latency decomposition, queued behind whatever else
# is on the box.
#
# WHAT IT PRODUCES. Three passes over `d__hdm_hb` (host bias, RdShared), one
# per CHA PMON group, each carrying the same two per-op media-traced cells
# (solo and unpaced ceiling). Together they answer where the 559 ns -> 7111 ns
# growth on that curve goes: the trace splits the victim's own read into
# pre / media / post on the device's clock, and the CHA group says how long
# the device's request sat in the HOST's TOR over the same cell.
#
# WHY IT WAITS. The FPGA is a singleton, and separately the CHA PMON counters
# are programmed socket-wide: two processes selecting CHA events clobber each
# other's selection with no error on either side. So this waits for BOTH
# reasons, and the wait is not optional even for the host-only probes.
#
# MATCH ON `comm`, NEVER ON THE COMMAND LINE. `pgrep -f <string>` matches any
# shell whose argv contains that string, including this script and including
# any other watcher waiting on the same thing; on 2026-08-19 that deadlocked
# two watchers against each other, each seeing the other's argv. `ps -eo comm=`
# gives the executable basename (kernel-truncated to 15 chars). Note that a
# `bash foo.sh` reads as `foo.sh`, NOT as `bash` — so the pattern below lists
# only probe BINARIES and can never match a watcher.
#
# WHY d__hdm_db IS NOT HERE. Device bias would be the natural negative control
# (the host resolves nothing, so the CHA columns should collapse to zero), but
# that row has hard-reset this host four times at both hints, with and without
# an interferer, and the probe now refuses it outright. See
# doc/opened_issues/hdm_db_nc_host_reset.md.
set -u
cd "$(dirname "$0")/../../.."
S=$(date +%Y%m%d_%H%M)
OUT=log/device_bw_lat
LOG=$OUT/decomp1_runner.log

# log/device_bw_lat/ is ROOT-OWNED — every probe that ever created it ran under
# sudo. A plain `exec >>"$LOG"` there fails with EACCES, and bash does not
# abort on a failed exec redirect: the script keeps running with stdout still
# pointing wherever it was, which for a detached run is /dev/null. That is a
# silent blind run, and it is exactly what happened on the first launch of this
# script. Take ownership of the DIRECTORY only (not -R: the existing run dirs
# stay root-owned, and chowning them would rewrite hundreds of frozen files),
# then prove the redirect worked before trusting it.
sudo mkdir -p "$OUT"
sudo chown "$USER:$USER" "$OUT"
exec >>"$LOG" 2>&1
if [ ! -w "$LOG" ]; then
    echo "[decomp1] FATAL: cannot write $LOG — refusing to run blind" >&2
    exit 1
fi

say() { echo "[decomp1] $(date -Is) $*"; }
die() { say "ABORT: $*"; sync; exit 1; }

# SINGLE INSTANCE, ENFORCED. Two copies of this watcher armed at 06:13 on
# 2026-08-19 (one from a relaunch, one from a concurrent edit) and both would
# have fired the moment the box went quiet -- two device_bw_lat_probe processes
# on a singleton FPGA, which is the exact thing that wedged this hardware past
# all software recovery on 2026-08-08 and needed a power cycle.
#
# The lock is held on fd 9 for the life of the script, so it is released by the
# kernel whichever way this exits -- including SIGKILL, where a trap would not
# run. A second copy exits 0, not 1: losing the race is the correct outcome,
# not a failure anyone needs to be paged about.
LOCK=$OUT/.decomp1.lock
exec 9>"$LOCK" || die "cannot create the lock file $LOCK"
if ! flock -n 9; then
    say "another decomp1 watcher already holds $LOCK -- this copy exits"
    exit 0
fi
say "lock acquired (pid $$)"

BDF=0000:bd:00.1
HDM_NODE=2                 # d__hdm_hb allocates here; confirmed by hdm_discover
RATES="off,25,75,130,190,250,290,0"
TRACE_RATES="off,0"

say "======== decomp1 armed, stamp=$S ========"

# ---- step 0: wait for the box ----------------------------------------
others_running() {
    ps -eo comm= | grep -qE '^(device_bw_lat_p|home_interf_pro|sf_knee_lifetim|coh_runner|bw_run|tgen_test|host_bw_lat_pro|host_hdm_bw_la)$'
}
say "waiting for other probes to exit (matching on comm, not argv)"
while others_running; do sleep 20; done
say "box is quiet; settling 30 s"
sleep 30
others_running && die "something else grabbed the box during the settle"

# ---- step 1: preconditions -------------------------------------------
say "RAS check (the first thing to look at, always)"
sudo ras-mc-ctl --errors 2>&1 | head -3

sudo modprobe msr 2>/dev/null
# Re-applied because a reboot resets them: the three kernel features that read
# or migrate arbitrary pages in the background.
sudo sysctl -w kernel.numa_balancing=0 vm.compaction_proactiveness=0 >/dev/null
echo 0 | sudo tee /sys/kernel/mm/ksm/run >/dev/null

# CHECK the hugepage pool before writing it. Writing nr_hugepages makes the
# kernel compact and migrate pages, and a migration READS its source — the one
# action that preceded an unexplained host reset. If the pages are already
# there, do not touch it.
HP=/sys/devices/system/node/node$HDM_NODE/hugepages/hugepages-1048576kB
FREE=$(cat $HP/free_hugepages)
say "node$HDM_NODE 1G hugepages: $FREE free of $(cat $HP/nr_hugepages)"
if [ "$FREE" -lt 1 ]; then
    say "reserving 2x 1G on node $HDM_NODE (pool was short; this triggers compaction)"
    echo 2 | sudo tee $HP/nr_hugepages >/dev/null
    sleep 3
    FREE=$(cat $HP/free_hugepages)
    say "  now $FREE free"
fi
[ "$FREE" -lt 1 ] && die "no free 1 GiB hugepage on node $HDM_NODE; the device buffer cannot be allocated"

say "re-arming the BAR (a PCIe reset clears it; all MMIO fails silently without it)"
sudo setpci -s $BDF COMMAND=0x006

# ---- step 2: the wedge gate ------------------------------------------
# One op. Misdriving target_hdm wedges the DCOH MSHR and only a POWER CYCLE
# recovers it — not even a CXL reset. Paying one op beats finding out later.
say "HDM wedge gate (one op)"
sudo bin/device_bw_lat_probe --row d__hdm_hb --hdm-smoke \
     --out-dir $OUT/decomp1_smoke_$S || die "HDM smoke failed — do not proceed"
sync

# ---- step 3: validate the NEW instruments before spending on them ----
# This code has never run on hardware. One solo cell plus one traced cell,
# about 20 s, and then a programmatic gate: if the trace does not close, three
# full passes would just be three copies of the same broken number.
say "validation run (1 solo cell + 1 traced cell)"
VDIR=$OUT/decomp1_validate_$S
sudo bin/device_bw_lat_probe --row d__hdm_hb --hint shared \
     --rates off --reps 1 --cha-group prq \
     --trace-rates off --trace-secs 2 \
     --out-dir $VDIR > $VDIR.stdout.log 2>&1
say "  rc=$?"
sync
sudo chown -R "$USER:$USER" $VDIR $VDIR.stdout.log 2>/dev/null

python3 - "$VDIR/result.csv" <<'EOF'
import csv, sys
rows = list(csv.DictReader(open(sys.argv[1])))
lad = [r for r in rows if r.get("traced") == "0"]
tr  = [r for r in rows if r.get("traced") == "1"]
fails = []
def need(c, msg):
    if not c: fails.append(msg)

need(tr, "no traced cell in the run at all")
if tr:
    t = tr[0]
    f = lambda k: float(t[k] or 0)
    need(t["valid"] == "1", "traced cell invalid: %s" % t["invalid_reason"])
    need(f("hdm_cov") >= 0.99,
         "media coverage %.4f < 0.99 — the ring dropped beats even solo" % f("hdm_cov"))
    need(f("media_n") >= 1000, "only %d paired media ops" % f("media_n"))
    need(f("pre_p50_ns") > 0 and f("post_p50_ns") > 0 and f("total_p50_ns") > 0,
         "TGEN frame gave no issue/complete legs (pre=%.1f post=%.1f total=%.1f)"
         % (f("pre_p50_ns"), f("post_p50_ns"), f("total_p50_ns")))
    if f("total_p50_ns") > 0:
        seg = f("pre_p50_ns") + f("media_p50_ns") + f("post_p50_ns")
        resid = f("total_p50_ns") - seg
        need(abs(resid) <= 0.05 * f("total_p50_ns"),
             "segments do not close: total %.1f vs pre+media+post %.1f (residual %.1f)"
             % (f("total_p50_ns"), seg, resid))
        # THE PACING CHECK. The traced victim is rate-paced; that is only
        # harmless if its per-op total still matches the unpaced ladder cell
        # measured in this same run.
        if lad and float(lad[0]["lat_p50_ns"] or 0) > 0:
            lp = float(lad[0]["lat_p50_ns"])
            need(abs(f("total_p50_ns") - lp) <= 0.15 * lp,
                 "paced traced total %.1f ns vs unpaced ladder p50 %.1f ns "
                 "(>15%%) — pacing is NOT harmless, do not trust the segments"
                 % (f("total_p50_ns"), lp))
        print("  segments: pre %.1f + media %.1f + post %.1f = %.1f, total %.1f "
              "(residual %+.1f)" % (f("pre_p50_ns"), f("media_p50_ns"),
                                    f("post_p50_ns"), seg, f("total_p50_ns"), resid))
    print("  coverage %.4f, %d media ops, %s unmatched, cap_lost %s"
          % (f("hdm_cov"), int(f("media_n")), t["media_unmatched"], t["cap_lost"]))
    print("  cha[s1] = %s %s %s %s (group %s)"
          % (t["cha_s1_ev0"], t["cha_s1_ev1"], t["cha_s1_ev2"], t["cha_s1_ev3"],
             t["cha_group"]))
if lad:
    print("  ladder solo p50 = %s ns" % lad[0]["lat_p50_ns"])
if fails:
    print("GATE FAILED:")
    for m in fails: print("  - " + m)
    sys.exit(1)
print("GATE PASSED")
EOF
[ $? -ne 0 ] && die "validation gate failed — see $VDIR/result.csv; NOT running the full passes"
say "validation gate passed"

# ---- step 4: the three passes ----------------------------------------
# One run per CHA group: the occupancy events are counter-0-only, so a group
# is the unit of what can be observed at once. Same ladder and same two traced
# cells in each, so the groups are directly comparable cell by cell.
for G in prq torq_cxl torq; do
    D=$OUT/decomp1_${G}_$S
    say "pass $G -> $D"
    sudo bin/device_bw_lat_probe --row d__hdm_hb --hint shared \
         --rates "$RATES" --reps 3 --cha-group $G \
         --trace-rates "$TRACE_RATES" --trace-secs 2 \
         --out-dir $D > $D.stdout.log 2>&1
    say "  rc=$?"
    sync
    sudo chown -R "$USER:$USER" $D $D.stdout.log 2>/dev/null
    others_running && die "another probe appeared mid-campaign"
done

# ---- step 5: reduce --------------------------------------------------
say "analyze"
python3 python/experiments/device_bw_lat/analyze.py \
    $OUT/decomp1_prq_$S $OUT/decomp1_torq_cxl_$S $OUT/decomp1_torq_$S \
    --out $OUT/decomp1_analysis_$S
sync
say "======== decomp1 ALL DONE stamp=$S ========"
