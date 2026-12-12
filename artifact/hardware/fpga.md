# Verify the FPGA interface

[Hardware overview](README.md) · [Host checklist](host.md) · [Register reference](../../doc/fpga_spec.md) · [Walker guide](../../doc/tgen_walker_host_guide.md)

## What is included

The [traffic monitor sources](../../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/) contain the SystemVerilog for the register arbiter, CLST and HDM monitors and traffic generator. Start with [traffic_monitor.sv](../../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/traffic_monitor.sv) for wiring and [traffic_generator_pkg.sv](../../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/traffic_generator_pkg.sv) for command definitions.

The original integration used Quartus Pro 25.3 and the Intel Agilex 7 R-Tile CXL example design. The vendor project, generated IP, constraints and programmed image are external. Building a new image requires those inputs and integration of the clock, reset, Avalon-MM, AXI and monitoring interfaces. Host builds do not synthesize or program a board.

## Before issuing traffic

- Match the image to the [host register definitions](../../include/device/traffic_generator.h). Use the [64-bit MMIO helpers](../../include/device/avmm.h) `rd64` and `wr64` for TGEN and CLST. An isolated 32-bit access at a four-byte offset can silently drop a write or return zero.
- For every physical span touched, including strides and walker addresses, call [hdm_pa_membership](../../include/device/hdm_discover.h) against the verified HDM node. Set `target_hdm` (`TGEN_CACHE_HINT[6]`, forwarded to `a{r,w}user[5]`) to 1 for `HDM_PA_INSIDE` and 0 for verified host DRAM outside. Refuse mixed, unknown or unreadable mappings. A wrong bit can wedge the coherence controller until a power cycle. This routing bit is independent of [Device Bias](README.md).
- Check both idle ports. Mode, rate, walker control and write strobes can outlive a task, process or soft reset. Establish the intended configuration before every launch and check cleanup after interruption.

## Check partial-write support

With [PF1 verified](host.md) and the generator idle, run the read-only [capability probe](../../src/tools/tgen_pw_probe.c).

```sh
make tgen_pw_probe
sudo ./bin/tgen_pw_probe --bdf "${BDF:?verify PF1 first}"
```

Require exit 0 and `TGEN_PW_ID=0x0000000001015057` on both banks for partial writes. Also inspect each `wstrb`. A successful capability check can still report an armed partial mask. Stop if either idle bank has an unexpected value. A full line needs `0xffffffffffffffff` on each port. Use the [driver](../../src/device/traffic_generator.c) to configure the strobe before CONFIG and restore all ones on exit. Check byte correctness with the [partial-write smoke procedure](../../python/experiments/partial_write_paths/README.md) before measuring.

An older image can discard mask writes yet complete the expected number of operations. With hints `nc` and `nc_push`, full lines select `WOWrInvF` and `ItoMWr` respectively. Partial lines select `WOWrInv` and `WrInv`. The source timestamp is `0x202609100240`, while the recorded partial-write image reported `0x202609100400`. The exact build provenance is unknown. Record the observed timestamp and capability values with new data.
