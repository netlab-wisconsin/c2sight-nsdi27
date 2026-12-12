# Corners, counters and traces

[Experiment index](README.md) · [Analysis](../analysis.md) · [Hardware precautions](../../hardware/README.md)

## Verify a reference stream offline

```sh
make tlt_trace_tool
./bin/tlt_trace_tool verify tests/unit/data/tlt_sample
```

The [sample](../../../tests/unit/data/tlt_sample/README.md) contains 32 memory references plus the two region boundaries. Expect `verify=pass`, `records=34` and `kind_mem=32`. This checks the [trace reader](../../../src/experiments/track_less_trace_sim/trace/tlt_trace_tool.c). A memory reference stream contains no measured CXL latency.

For simulation, follow the [workload patches](../../../src/experiments/track_less_trace_sim/trace/patches/), [profile inputs](../../../src/experiments/track_less_trace_sim/profiles/inputs/), [DCOH](../../../src/experiments/track_less_trace_sim/profiles/v1_dcoh/) and [ideal profiles](../../../src/experiments/track_less_trace_sim/profiles/v1_ideal/) and [comparison script](../../../python/experiments/track_less_trace_sim/smoke/compare.py). The v1 model uses different timing and associativity assumptions from the paper.

## Count one host and device operation pair on the rig

After [host setup](../../hardware/host.md) and [image checks](../../hardware/fpga.md), use the verified PF1 address in `BDF`. This example needs root and an exclusive device.

```sh
make coh_runner
sudo ./bin/coh_runner "${BDF:?set BDF to the verified PF1 address}" --cell RAR.A.Hc.RD_SHARED.host --repeats 4
```

Read the host-to-device snoop count for the test region. The matrix driver compares counts against a lifecycle prediction. Use the separate cacheline latency probe for timing. A [corner](../../../src/coherence/corner.c) such as `S1.S0_M.S1_R` fixes home, holder, initial state, requester and operation. [Preparation](../../../src/coherence/line_state.c) and a state check can themselves change the line.

For Table 4 and Appendices A.4–A.5, compare [work and idle windows](../../../src/coherence/instruments.c) per counter and agent before normalizing by operations. Record pass agreement. A [CLST transition](../../../src/device/clst_mon.c) reports a cache-line state change. A self-hit may produce no transition, so a missing event cannot be assigned a zero-duration request.

## Experiment directory

| Question or task | Host code | Drivers and analysis |
| --- | --- | --- |
| Predict and count coherence snoops | [coh_matrix](../../../src/experiments/coh_matrix/README.md) | [coh_matrix](../../../python/experiments/coh_matrix/coh_matrix.py) |
| Time one state transition at a time | [cacheline_latency](../../../src/experiments/cacheline_latency/README.md) | [cacheline_latency](../../../python/experiments/cacheline_latency/cacheline_state_lat_sweep.py) |
| Check sharer eviction and line preparation | [host_line_state](../../../src/experiments/host_line_state/README.md) | [host_line_state](../../../python/experiments/host_line_state/sharer_evict_run.py) |
| Survey demand and flush events by corner | [cxl_corner_pmon_refresh](../../../src/experiments/cxl_corner_pmon_refresh/README.md) | [cxl_corner_pmon_refresh](../../../python/experiments/cxl_corner_pmon_refresh/README.md) |
| Measure bulk device cache walks | [device_flush](../../../src/experiments/device_flush/README.md) | [device_flush](../../../python/experiments/device_flush/README.md) |
| Check device address selection with counters | [device_cha_set_walker](../../../src/experiments/device_cha_set_walker/README.md) | — |
| Attribute cold-read counts by phase | — | [cold_read_window](../../../python/experiments/cold_read_window/README.md) |
| Check LLC event behavior | [llc_counter_smoke](../../../src/experiments/llc_counter_smoke/README.md) | [llc_counter_smoke](../../../python/experiments/llc_counter_smoke/README.md) |
| Separate contributions to LLC counts | [llc_breakdown_counters](../../../src/experiments/llc_breakdown_counters/README.md) | [llc_breakdown_counters](../../../python/experiments/llc_breakdown_counters/README.md) |
| Capture and replay memory references | [track_less_trace_sim](../../../src/experiments/track_less_trace_sim/README.md) | [track_less_trace_sim](../../../python/experiments/track_less_trace_sim/README.md) |
