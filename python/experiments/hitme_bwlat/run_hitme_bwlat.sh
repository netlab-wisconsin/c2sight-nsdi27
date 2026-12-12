#!/usr/bin/env bash
# python/experiments/hitme_bwlat/run_hitme_bwlat.sh
#
# The HitMe bw-lat campaign driver.
# Design spec: doc/specs/2026-08-27-hitme-bwlat-ds.zh.md
# Results:     doc/opened_issues/hitme_bwlat/README.md
#
# It runs the three phases IN ORDER and stops at the first one whose gates are
# not clean, because every later phase reads a number the earlier one froze:
#   0  the probe-path oracle       -> the construction, and the local-hit
#                                     classifier
#   1  the pressure calibration    -> the attempt ceiling the rate rungs scale
#   2  the formal bw-lat matrix
#
# Every knob is X="${X:-default}" so a campaign overrides by ENVIRONMENT, never
# by editing this file.
#
#   ./run_hitme_bwlat.sh              # smoke: the ds's minimal first round
#   ./run_hitme_bwlat.sh full         # the formal matrix
#   ./run_hitme_bwlat.sh 1 2          # re-enter at a phase (see BASE= below)
#
# THE RIG IS A SINGLETON, twice over: the FPGA (TGEN FSM, CLST, HDM monitor)
# and the CHA PMON -- plat_cha_program() rewrites all 64 boxes on BOTH sockets,
# so "I will use another CHA" is not isolation. This script takes a lock and
# refuses to start while another probe is alive. Truncate process names to 15
# characters when you look yourself: `comm` is 15 bytes wide, so
# hitme_bwlat_probe prints as `hitme_bwlat_pro` and a full-name grep matches
# nothing.

set -u
cd "$(dirname "$0")/../../.."

PROBE="${PROBE:-bin/hitme_bwlat_probe}"
LOCK="${LOCK:-log/hitme_bwlat/.rig.lock}"
TS=$(date +%Y%m%d_%H%M)
MODE="${1:-smoke}"
case "$MODE" in 0|1|2) MODE="steps"; STEPS=" $* ";; *) STEPS=" 0 1 2 ";; esac

# --- placement ------------------------------------------------------------
# CHA Y must sit in CHA X's own controller-reachability half or G_IMC_BALANCE
# is unsatisfiable and the failure looks exactly like undersampling. On this
# part the half is simply `cha < 16`.
CHA_X="${CHA_X:-15}"
CHA_Y="${CHA_Y:-0}"
NODE="${NODE:-0}"                       # the HOME node; its package is S0
HOME_CPU="${HOME_CPU:-4}"
REQ_CPU="${REQ_CPU:-36}"
PRESS_S0="${PRESS_S0:-8}"
PRESS_S1="${PRESS_S1:-40}"
MAP_IN="${MAP_IN:-log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt}"

# --- construction ---------------------------------------------------------
# MEASURED 2026-08-27: `flush` DEALLOCATES the entry (hit/op 1.00 -> 0.00,
# dir/op 0.00 -> 1.00, five banks, both requesters), so it is the NO-ENTRY
# CONTROL and `evict` is the probe construction. Do not swap them back.
CONSTRUCT="${CONSTRUCT:-evict}"
EVICT_MB="${EVICT_MB:-192}"

# --- pressure -------------------------------------------------------------
PAIRS="${PAIRS:-8}"
SHARD="${SHARD:-64}"
PAIRS_LADDER="${PAIRS_LADDER:-1,2,4,8,12}"

# --- windows --------------------------------------------------------------
WINDOW_MS="${WINDOW_MS:-60}"
DELAY_MS="${DELAY_MS:-1}"               # this IS the probe entry's age
BIN_MS="${BIN_MS:-2}"
PROBE_N="${PROBE_N:-96}"
PASSES="${PASSES:-H}"

case "$MODE" in
  full)  BASE="${BASE:-log/hitme_bwlat/v1_$TS}"; REPS="${REPS:-5}"
         RATES="${RATES:-parked,0.125,0.25,0.5,0.75,unpaced}"; BANKS="${BANKS:-5}" ;;
  steps) BASE="${BASE:-log/hitme_bwlat/v1_$TS}"; REPS="${REPS:-5}"
         RATES="${RATES:-parked,0.125,0.25,0.5,0.75,unpaced}"; BANKS="${BANKS:-5}" ;;
  *)     BASE="${BASE:-log/hitme_bwlat/smoke_$TS}"; REPS="${REPS:-2}"
         RATES="${RATES:-parked,unpaced}"; BANKS="${BANKS:-5}" ;;
esac
PATHS="${PATHS:-InterC,InterCD}"
RELS="${RELS:-same,diff}"
CEILING="${CEILING:-}"                  # empty -> read it out of phase 1

want() { case "$STEPS" in *" $1 "*) return 0;; *) return 1;; esac; }

# THE ORACLE VERDICT IS A MEDIAN OVER BANKS, and its tolerances were frozen
# from a FIVE-bank Phase 0. Fewer banks does not make the verdict noisier in a
# way a reader can see -- it makes it a median of two, i.e. a mean, which one
# unlucky bank moves past the cap. Measured 2026-08-27: the same InterCD
# construction that passes at five banks fails at two on the directory cap
# alone. Refuse rather than let a smoke run report a construction as broken.
if [ "$BANKS" -lt 5 ]; then
  echo "REFUSED: --banks $BANKS. The Phase-0 verdict is a median over banks and"
  echo "         its caps were frozen from five; below that the verdict is a"
  echo "         coin flip on the device path. Raise BANKS."
  exit 1
fi

# ---- the rig lock --------------------------------------------------------
mkdir -p "$(dirname "$LOCK")" "$BASE"
if pgrep -x hitme_bwlat_pro >/dev/null 2>&1; then
  echo "REFUSED: another hitme_bwlat_probe is running (comm is 15 bytes, so it"
  echo "         prints as hitme_bwlat_pro). The CHA PMON is a rig singleton."
  exit 1
fi
for p in home_interf_pro device_bw_lat_p host_bw_lat_pro hitme_warm_col \
         imc_pa_map_pro coh_runner bw_run walker_probe; do
  if pgrep -x "$p" >/dev/null 2>&1; then
    echo "REFUSED: $p is running. It owns the CHA PMON and/or the FPGA."
    exit 1
  fi
done
echo "pid=$$ who=hitme_bwlat base=$BASE start=$(date -Is)" > "$LOCK"
trap 'rm -f "$LOCK"' EXIT

# ---- the prefetchers -----------------------------------------------------
# The C probe turns them off per core through plat_cpu_prefetch_off() and
# restores on exit AND on SIGINT/SIGTERM, so this is only the audit: record
# the as-found value, and refuse to start on a leaked 0x2f from a killed run.
AS_FOUND=$(sudo rdmsr -a 0x1a4 2>/dev/null | sort -u | tr '\n' ',' | sed 's/,$//')
echo "msr 0x1a4 as found: $AS_FOUND"
# ANY core at 0x2f, not just all of them. A run killed by a signal the restore
# path cannot catch (SIGKILL, an abort()) leaves it on exactly the handful of
# cores it used -- which are the cores the NEXT run will use -- so a
# whole-machine test would miss precisely the case that matters. A leaked 0x2f
# is invisible in every number it corrupts and it is self-perpetuating.
LEAKED=$(sudo rdmsr -a 0x1a4 2>/dev/null | grep -c '^2f$' || true)
if [ "${LEAKED:-0}" != "0" ]; then
  echo "REFUSED: MSR 0x1a4 reads 0x2f on $LEAKED core(s) -- a previous run was"
  echo "         killed before it could restore. Find the machine's own value"
  echo "         (this box is 0x20) and put it back on those cores:"
  echo "           for c in \$(seq 0 127); do \\"
  echo "             [ \"\$(sudo rdmsr -p \$c 0x1a4)\" = 2f ] && sudo wrmsr -p \$c 0x1a4 0x20; \\"
  echo "           done"
  exit 1
fi

# ---- the BAR -------------------------------------------------------------
# A PCIe reset clears Memory-Space + Bus-Master and every MMIO then fails
# silently. There is no C helper; re-arm here and let preflight record it.
BDF="${BDF:-0000:bd:00.1}"
case "$PATHS" in *InterCD*) sudo setpci -s "$BDF" COMMAND=0x0146 ;; esac

COMMON=(--map-in "$MAP_IN" --node "$NODE" --home-cpu "$HOME_CPU"
        --req-cpu "$REQ_CPU" --press-cpu-s0 "$PRESS_S0" --press-cpu-s1 "$PRESS_S1"
        --cha-x "$CHA_X" --cha-y "$CHA_Y" --construct "$CONSTRUCT"
        --evict-mb "$EVICT_MB" --pairs "$PAIRS" --shard-lines "$SHARD"
        --probe-n "$PROBE_N" --window-ms "$WINDOW_MS" --probe-delay-ms "$DELAY_MS"
        --bin-ms "$BIN_MS")

# WAIT FOR THE 1 GiB PAGE TO COME BACK.
# The probe takes one 1 GiB hugepage and the kernel does not always have it
# back in the pool by the time the next phase starts -- observed 2026-08-27, a
# phase refusing with "pool has 0 free" while `free_hugepages` read 2 a few
# seconds later. The probe is right to refuse rather than fall back to 4 K
# pages (the page size is part of the experiment), so the driver waits instead.
wait_1g() {
  local f=/sys/devices/system/node/node$NODE/hugepages/hugepages-1048576kB/free_hugepages
  local i=0
  while [ "$(cat "$f" 2>/dev/null || echo 0)" -lt 1 ]; do
    i=$((i+1))
    if [ "$i" -gt 60 ]; then
      echo "REFUSED: no free 1 GiB hugepage on node $NODE after 60 s. Reserve one:"
      echo "  echo 1 | sudo tee $f"
      return 1
    fi
    sleep 1
  done
  return 0
}

run_phase() {                            # $1 = phase digit, $2.. = extra args
  local ph="$1"; shift
  local out="$BASE/p$ph"
  wait_1g || exit 1
  echo "=== phase $ph -> $out"
  sudo "$PROBE" --phase "$ph" "${COMMON[@]}" "$@" \
       --label "$MODE p$ph" --out-dir "$out" > "$out.log" 2>&1
  local rc=$?
  grep -E "VERDICT|ceiling|CLASSIFIER|probe_local_hit_max|REFUSED" "$out.log" || true
  if [ "$rc" -eq 1 ]; then
    echo "STOP: phase $ph REFUSED before measuring (rc=1). See $out.log."
    echo "      Resume with:  BASE=$BASE $0 $ph"
    exit 1
  fi
  return "$rc"
}

if want 0; then
  # Phase 0 also runs the no-entry CONTROL, because "the entry is alive" is
  # only meaningful against "the entry is gone" built the same way.
  run_phase 0 --paths "$PATHS" --banks "$BANKS"
  P0RC=$?
  CTRL="$BASE/p0_control"
  mkdir -p "$CTRL"
  wait_1g || exit 1
  sudo "$PROBE" --phase 0 "${COMMON[@]}" --construct flush --paths "$PATHS" \
       --banks "$BANKS" --label "$MODE p0 no-entry control" \
       --out-dir "$CTRL" > "$CTRL.log" 2>&1
  grep -E "VERDICT" "$CTRL.log" || true
  if [ "${P0RC:-0}" -ne 0 ]; then
    echo "STOP: a probe path failed its oracle. Nothing downstream of it is"
    echo "      interpretable -- fix the construction, do not run on."
    exit 2
  fi
fi

if want 1; then
  run_phase 1 --paths InterC --pairs-ladder "$PAIRS_LADDER" \
              --window-ms 200 --rels "$RELS"
  CEILING=$(grep -oE 'ceiling attempt rate = [0-9.]+' "$BASE/p1.log" \
            | tail -1 | awk '{print $NF}')
  echo "phase-1 attempt ceiling = ${CEILING:-<none>} Mops/s"
fi

if want 2; then
  if [ -z "$CEILING" ]; then
    echo "STOP: phase 2 needs an attempt ceiling. Run phase 1, or pass"
    echo "      CEILING=<Mops> explicitly. The rate rungs are FRACTIONS of a"
    echo "      rate the generator has been shown to reach; a made-up ceiling"
    echo "      makes every rung label a fiction (the x axis itself is always"
    echo "      the ACHIEVED verified hit rate, so the data stay honest -- the"
    echo "      labels do not)."
    exit 1
  fi
  run_phase 2 --paths "$PATHS" --rels "$RELS" --rates "$RATES" --reps "$REPS" \
              --passes "$PASSES" --ceiling-mops "$CEILING"
  echo "phase 2 exit $?  (2 = at least one cell failed a gate; its rows are"
  echo "                  kept with admitted=0 and must not be deleted)"
fi

# The probe runs as root, so its run directories are root-owned and the
# reducer -- which writes analysis/ INTO them -- cannot create the directory.
sudo chown -R "$(id -u):$(id -g)" "$BASE" 2>/dev/null || true

echo "campaign base: $BASE"
python3 python/experiments/hitme_bwlat/reduce.py "$BASE" || true
