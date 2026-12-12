# Prepare the host

[Hardware overview](README.md) · [FPGA checks](fpga.md) · [Host interfaces](../../doc/host_spec.md)

## Reserve the machine

Use a dedicated Linux host with exclusive access to the generator, its two ports and the uncore performance counters. Stop competing collectors before running an experiment. Use the campaign lock where provided. Keep a single CLST monitor per process because the driver shares static counters. Even host-only counter experiments may change machine-wide state.

Record the boot, CPU and NUMA topology, CXL attachment, image identity and initial counter, frequency and prefetch settings. The reference host calls socket 1 local to the device and socket 0 remote. Recheck CPU, holder and page placement after a reboot. Pin and warm timed cores and holder cores as described in the [host reference](../../doc/host_spec.md).

## Identify the PCI function

These inspection commands require the Linux topology and PCI utilities. Replace the example bus, device and function (BDF) with the address verified on your host before using it.

```sh
lscpu -e=CPU,NODE,SOCKET,CORE
numactl --hardware
lspci -Dnn
BDF=0000:bd:00.1
lspci -Dvv -s "$BDF"
ls -l "/sys/bus/pci/devices/$BDF/resource2"
sudo setpci -s "$BDF" COMMAND
```

Match the board, PF1 and BAR2 to the loaded design. Some tools default to the example address. Pass the verified BDF explicitly, checking whether the tool takes a positional argument or `--bdf`. Skip PCI setup for host-only probes with no BAR dependency.

Memory Space and Bus Master must both be enabled. Check that the hexadecimal COMMAND value masked by `0x0006` equals `0x0006`. PCI resets can clear these bits. If either is missing, stop before MMIO. Only the operator of a verified, idle and trusted function should enable bus mastering. On that function the following masked write sets just the two required bits. Read back before proceeding.

```sh
sudo setpci -s "${BDF:?verify PF1 first}" COMMAND=0006:0006
sudo setpci -s "$BDF" COMMAND
```

## Check privileges and memory

Live probes can need root access to sysfs BAR mappings, physical frame numbers in `/proc/self/pagemap`, per-CPU `/dev/cpu/*/msr` nodes and enough locked memory for `mlock`. Review the [preflight implementation](../../src/platform/plat_preflight.c) for the selected probe. Where enabled it records findings in `manifest.json` and may clear a leaked PMON freeze. Do not use it as a read-only health check on a shared machine.

For host-managed device memory (HDM), [discover the node](../../include/device/hdm_discover.h), fault in the allocation and verify each page with `hdm_verify_page`. The OS can fall back to another node. Keep pages stable through completion and separately [check physical ranges](fpga.md) before giving any address to the generator. Save each run in its own directory. Verify that settings are restored and both ports idle before releasing the machine.
