# Paths, saturation and latency breakdown

[Experiment index](README.md) · [Figure guide](../figures.md) · [Hardware precautions](../../hardware/README.md)

Choose the initial holder and home before comparing operations. A loop that repeatedly hits its own cache cannot establish the cost of fetching another core's Modified line.

| Path | Starting condition | Paper | First comparison |
| --- | --- | --- | --- |
| 1 | Local Modified holder | Figure 5 | Read another core's line using the [forwarding sweep](../../../python/experiments/path1_bw_lat/README.md) |
| 2 | Local home, cold line | Figure 7 | Compare host and device service, then vary self-load |
| 3 | Remote Modified holder | Figure 9 | Check [direct return counts](../../../python/experiments/path3breakdown/README.md) against forwarding latency |
| 4 | Remote home, cold line | Figure 13 | Repeat the home comparison across sockets |

## Check the device admission calculation offline

How much latency accrues before a read address is accepted? Run the synthetic tests for the [admission reducer](../../../python/experiments/device_bw_lat/adm_split.py) and render the Path 2 panels independently.

```sh
python3 -m pytest -q python/experiments/device_bw_lat/test_adm_split.py
python3 artifact/run.py figure 7
```

Expect passing tests and PDFs in `output/figure-7/`. For one batch, 1,000 valid cycles should split into 200 stalled and 800 accepted cycles. With a 400 MHz clock, the mean admission wait is 200 × 2.5 ns / 800 = 0.625 ns per request. The reducer rejects inconsistent counts and zero acceptances. Subtract this wait from the same batch's mean latency. The median over a different window cannot supply that mean.

On hardware, retain the operation, port count, holder placement, offered rate and achieved bandwidth. Figure 4's generator-limited points give lower bounds. Keep GB/s and GiB/s distinct and distinguish 63-byte partial payloads from 64-byte full lines. Check the [image and both write masks](../../hardware/fpga.md) before interpreting a partial write. Counter residencies can overlap and modeled stages leave residuals.

## Experiment directory

| Question or task | Host code | Drivers and analysis |
| --- | --- | --- |
| Sweep working set across cache levels | [ws_hierarchy](../../../src/experiments/ws_hierarchy/README.md) | [ws_hierarchy](../../../python/experiments/ws_hierarchy/run_ws_hierarchy.py) |
| Forward from a different core's Modified line | — | [path1_bw_lat](../../../python/experiments/path1_bw_lat/README.md) |
| Vary host bandwidth and thread count | [host_bw_lat](../../../src/experiments/host_bw_lat/README.md) | [host_bw_lat](../../../python/experiments/host_bw_lat/README.md) |
| Sweep device load, measure latency and queueing | [device_bw_lat](../../../src/experiments/device_bw_lat/README.md) | [device_bw_lat](../../../python/experiments/device_bw_lat/README.md) |
| Locate the device throughput ceiling | [device_bw_ceiling](../../../src/experiments/device_bw_ceiling/README.md) | [device_bw_ceiling](../../../python/experiments/device_bw_ceiling/run_device_bw_ceiling.py) |
| Check the gain from the second AXI port | [dualport_bw](../../../src/experiments/dualport_bw/README.md) | [dualport_rerun](../../../python/experiments/dualport_rerun/README.md) |
| Vary outstanding requests and measure victim costs | [device_admission](../../../src/experiments/device_admission/README.md) | [device_admission](../../../python/experiments/device_admission/README.md) |
| Compare device operations at saturation | — | [device_op_saturation](../../../python/experiments/device_op_saturation/README.md) |
| Compare host and device write ladders | — | [wr_saturation](../../../python/experiments/wr_saturation/README.md) |
| Check byte masks, latency and achieved write rate | — | [partial_write_paths](../../../python/experiments/partial_write_paths/README.md) |
| Test the read cost of a partial write | [path2_partial_write_read](../../../src/experiments/path2_partial_write_read/README.md) | [path2_partial_write_read](../../../python/experiments/path2_partial_write_read/run.py) |
| Separate request and return time in device reads | [latency_breakdown](../../../src/experiments/latency_breakdown/README.md) | [latency_breakdown](../../../python/experiments/latency_breakdown/analyze_bucket7.py) |
| Estimate table of requests (TOR) residency | [breakdown_tor_residency](../../../src/experiments/breakdown_tor_residency/README.md) | [breakdown_tor_residency](../../../python/experiments/breakdown_tor_residency/README.md) |
| Track host TOR delay under device pressure | — | [host_queueing](../../../python/experiments/host_queueing/README.md) |
| Test a Direct2Core explanation for a Path 2 residual | — | [d2c_return_path](../../../python/experiments/d2c_return_path/README.md) |
| Count direct data returns from a remote holder | — | [path3breakdown](../../../python/experiments/path3breakdown/README.md) |
| Split write latency by operation and holder | — | [wowrinvf_breakdown](../../../python/experiments/wowrinvf_breakdown/README.md) |
