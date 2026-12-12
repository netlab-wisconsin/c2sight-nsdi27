#!/usr/bin/env bash
# scripts/run_sf_rsf_share.sh — does the local SF share an array with the Remote SF?
#
# Pressure ONLY the Remote SF and watch a socket-1 core's own private-cache
# lines.  Three arms, differing only in WHERE the socket-0 fill lands:
#
#   fill_hdm    node 2.  A remote host copy of device memory is tracked by the
#               Remote SF, so this is the arm that loads it.       <- THE TEST
#   fill_dram1  node 1.  Same socket-0 cores, same fill sizes, same socket-1
#               CHAs serving every request -- but a remote copy of HOST DRAM is
#               tracked by the home's in-memory directory, not by the Remote SF.
#               So this arm has the traffic WITHOUT the Remote-SF pressure, and
#               it is what separates "the RSF evicted the SF" from "heavy remote
#               traffic evicts the SF".                        <- KEY CONTROL
#   fill_dram0  node 0.  Socket-0-local: socket 1 is not in the path at all.
#               The ambient floor.
#
# The s0 victims are HDM lines in every arm, so the s0 column doubles as the
# check that the pressure arm really did pressure the Remote SF: it must climb
# under fill_hdm and stay flat under both DRAM arms.  If it does not, the arm
# proves nothing about the s1 column either.
#
# READING IT
#   s1 evicts under fill_hdm but NOT under fill_dram1  => SHARED array
#   s1 evicts under both                               => generic traffic/LLC,
#                                                         inconclusive
#   s1 flat under all three                            => SEPARATE structures
set -u

OUT=${OUT:-log/sf_rsf_share_v1}
BIN=bin/sf_rsf_share_probe
S1_CPU=${S1_CPU:-32}          # socket 1
S0_VIC_CPU=${S0_VIC_CPU:-4}   # socket 0
S0_FILL_CPU=${S0_FILL_CPU:-5} # socket 0, a different physical core
VICTIMS=${VICTIMS:-64}
REPS=${REPS:-6}
MAXN=${MAXN:-800000}          # 48.8 MiB => 25 x 2 MiB hugepages per node
SWEEP=${SWEEP:-0,65536,131072,196608,262144,294912,327680,360448,393216,458752,524288,655360,786432}

say(){ printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
fail(){ printf '\033[1;31mFAIL: %s\033[0m\n' "$*" >&2; exit 1; }

[ "$(id -u)" -eq 0 ] || fail "needs root (pagemap, mlock, MSR prefetch control)"
[ -x "$BIN" ] || fail "$BIN missing — run 'make sf_rsf_share_probe'"

# THE MACHINE IS SHARED.  This probe touches no BAR and no traffic generator, so
# it cannot wedge the device -- but it streams tens of MiB of HDM per point, and
# another session's HDM bandwidth cell running at the same time would corrupt
# both measurements.  Wait for a sustained clear window rather than a single
# lucky sample of ps.
BUSY_RE='bw_run|bw_sweep|coh_runner|cacheline_state_latency|flush_walk_probe|cha_hash_probe|dcoh_dir_probe'
clear_for(){                       # clear_for <seconds>
  local need=$1 n=0
  while [ "$n" -lt "$need" ]; do
    if ps -eo cmd | grep -Ev 'grep|run_sf_rsf_share' | grep -qE "$BUSY_RE"; then
      n=0
    else
      n=$((n + 5))
    fi
    sleep 5
  done
}
if ps -eo cmd | grep -Ev 'grep|run_sf_rsf_share' | grep -qE "$BUSY_RE"; then
  say "another experiment is running — waiting for a 30 s clear window"
  ps -eo pid,cmd | grep -Ev 'grep|run_sf_rsf_share' | grep -E "$BUSY_RE" | head -4
fi
clear_for 30
say "machine clear — starting"

need=$(( MAXN * 64 / 2097152 + 2 ))
for n in 0 1 2; do
  free=$(cat /sys/devices/system/node/node$n/hugepages/hugepages-2048kB/free_hugepages)
  [ "$free" -ge "$need" ] || fail "node$n has $free x 2MiB hugepages, need $need"
done

mkdir -p "$OUT"
say "out $OUT  victims=$VICTIMS reps=$REPS  s1_cpu=$S1_CPU s0=$S0_VIC_CPU/$S0_FILL_CPU"

arm(){   # arm <label> <fill-node>
  local label=$1 fnode=$2
  say "$label — s0 fills node $fnode"
  $BIN --label "$label" --fill-node "$fnode" \
       --s1-cpu "$S1_CPU" --s0-vic-cpu "$S0_VIC_CPU" --s0-fill-cpu "$S0_FILL_CPU" \
       --s1-node 1 --victims "$VICTIMS" --reps "$REPS" --max-lines "$MAXN" \
       --page 2M --sweep "$SWEEP" 2>&1 | tee "$OUT/$label.log"
  [ "${PIPESTATUS[0]}" -eq 0 ] || fail "$label"
}

arm fill_hdm   2
arm fill_dram1 1
arm fill_dram0 0

say "done — $OUT"
