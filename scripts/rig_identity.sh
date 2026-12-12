#!/usr/bin/env bash
# rig_identity.sh — dump everything that could make two nominally identical
# SPR boxes behave differently in the uncore.
#
# Written 2026-08-17 for doc/opened_issues/local_sf_capacity_cross_rig.md:
# the local-SF capacity probe cliffs on host-2 and does not on
# host-3 at the SAME per-CHA touched footprint (75-1200x fewer
# SF_EVICTIONs).  Before blaming BIOS we have to prove the silicon matches.
#
# Run on EACH rig and diff the two outputs:
#     bash scripts/rig_identity.sh | tee /tmp/rig_$(hostname).txt
#
# sudo is only needed for the BIOS and MSR lines; everything else works as a
# normal user and the script degrades gracefully instead of failing.
set -u

say() { printf '%-26s %s\n' "$1" "$2"; }
hdr() { printf '\n===== %s =====\n' "$1"; }

hdr "identity"
say "hostname"        "$(hostname)"
say "kernel"          "$(uname -r)"
say "date"            "$(date -Is)"

hdr "cpu"
lscpu | grep -E '^(Model name|CPU family|Model|Stepping|Socket|Core\(s\) per socket|Thread\(s\) per core|CPU\(s\)|NUMA node\(s\)|CPU max MHz|CPU min MHz|Flags)' \
      | sed 's/  */ /g' | cut -c1-200
say "microcode"       "$(grep -m1 microcode /proc/cpuinfo | awk '{print $3}')"
if [ -r /sys/devices/system/cpu/cpu0/microcode/version ]; then
  say "microcode(sysfs)" "$(cat /sys/devices/system/cpu/cpu0/microcode/version)"
fi
say "smt/active"      "$(cat /sys/devices/system/cpu/smt/active 2>/dev/null || echo '?')"
say "smt/control"     "$(cat /sys/devices/system/cpu/smt/control 2>/dev/null || echo '?')"

hdr "caches (the SF/LLC geometry)"
lscpu -C 2>/dev/null || echo "lscpu -C unavailable"
echo "-- per-cpu0 cache index detail (ways / sets / size) --"
for i in /sys/devices/system/cpu/cpu0/cache/index*; do
  [ -d "$i" ] || continue
  printf '  %-4s L%-2s %-12s size=%-8s ways=%-4s sets=%-8s shared=%s\n' \
    "$(basename "$i")" "$(cat "$i"/level)" "$(cat "$i"/type)" \
    "$(cat "$i"/size)" "$(cat "$i"/ways_of_associativity)" \
    "$(cat "$i"/number_of_sets)" "$(cat "$i"/shared_cpu_list)"
done

hdr "numa / SNC"
numactl --hardware 2>/dev/null | grep -E '^(available|node [0-9]+ (cpus|size))' || echo "numactl unavailable"
say "node dirs"       "$(ls -d /sys/devices/system/node/node* 2>/dev/null | wc -l)"

hdr "uncore CHA boxes"
say "uncore_cha_* pmus" "$(ls -d /sys/bus/event_source/devices/uncore_cha_* 2>/dev/null | wc -l)"
say "uncore_imc_* pmus" "$(ls -d /sys/bus/event_source/devices/uncore_imc_* 2>/dev/null | wc -l)"
say "uncore_upi_* pmus" "$(ls -d /sys/bus/event_source/devices/uncore_*upi* 2>/dev/null | wc -l)"
say "uncore_cxl* pmus"  "$(ls -d /sys/bus/event_source/devices/uncore_cxl* 2>/dev/null | wc -l)"

hdr "bios / platform (needs sudo)"
if command -v dmidecode >/dev/null 2>&1; then
  for k in bios-vendor bios-version bios-release-date system-manufacturer \
           system-product-name baseboard-product-name; do
    say "$k" "$(sudo -n dmidecode -s "$k" 2>/dev/null | tail -1 || echo '(need sudo)')"
  done
else
  echo "dmidecode not installed"
fi

hdr "uncore frequency MSRs (needs sudo + msr module)"
for m in 0x620 0x621 0x2ff0; do
  v=$(sudo -n rdmsr -p 0 "$m" 2>/dev/null || echo '?')
  w=$(sudo -n rdmsr -p "$(lscpu -p=CPU,SOCKET | grep -v '^#' | awk -F, '$2==1{print $1; exit}')" "$m" 2>/dev/null || echo '?')
  say "MSR $m (s0/s1)" "$v / $w"
done

hdr "cxl / pcie"
lspci -nn 2>/dev/null | grep -iE 'cxl|compute express|Altera|Intel Corporation Device' | head -10 \
  || echo "(no lspci or nothing matched)"
say "cxl sysfs"        "$(ls /sys/bus/cxl/devices 2>/dev/null | tr '\n' ' ' || echo none)"

hdr "kernel cmdline"
cat /proc/cmdline
