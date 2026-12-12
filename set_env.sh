#!/usr/bin/env bash
# Host-side environment setup for the CXL coherence test stack.
# Run as root after every power cycle:
#   sudo ./set_env.sh
#
# Sets up the two host prerequisites bin/coh_runner checks before it runs a
# cell. Both are non-persistent and must be re-applied after a power cycle
# (the COMMAND bits also clear after a PCIe FLR / sysfs remove+rescan):
#   1. PCIe COMMAND MSE+BME — without these, BAR MMIO is silently dropped
#        ("[sanity] PCIe COMMAND = 0x.... — MSE and/or BME not set").
#   2. msr kernel module    — cha_mon / pmon_msr open /dev/cpu/N/msr
#        ("[cha_mon] /dev/cpu/0/msr not found.  Run: sudo modprobe msr").
set -u

BDF="${BDF:-0000:bd:00.1}"

if [[ ${EUID} -ne 0 ]]; then
    echo "set_env.sh: must run as root (try: sudo $0)" >&2
    exit 1
fi

# 1. Enable Memory Space (bit1) + Bus Master (bit2) on the FPGA PF1.
setpci -s "${BDF}" COMMAND=0x006

# 2. Load the MSR driver so the CHA PMU sampler can open /dev/cpu/N/msr.
modprobe msr

# Verify and report.
echo "PCIe COMMAND(${BDF}) = 0x$(setpci -s "${BDF}" COMMAND)"
if [[ -e /dev/cpu/0/msr ]]; then
    echo "msr: /dev/cpu/0/msr present"
else
    echo "WARNING: /dev/cpu/0/msr still missing after 'modprobe msr'" >&2
fi
