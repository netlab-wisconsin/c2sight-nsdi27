# Hardware prerequisites and stop conditions

[Manual](../../README.md) · [Offline setup](../docs/start.md) · [Experiment index](../docs/experiments/README.md)

The figure and differential checks run without a device. New measurements depend on the platform. The reference setup used a two-socket Intel Sapphire Rapids host and an Agilex 7 R-Tile CXL Type 2 design. The host counter encodings, address maps and FPGA register interface are specific to that setup.

1. Reserve the rig, verify placement and identify the correct PCI function using the [host checklist](host.md).
2. Verify the loaded image, control state and physical address range using the [FPGA checklist](fpga.md). The release contains monitor RTL. Integrating it requires an external vendor project.
3. Choose a single [experiment](../docs/experiments/README.md). Check its permissions and hardware dependencies before using any collection command in the source notes. Save the configuration and results before moving on.

See [H04](review.md) for the reserved read comparison and separate operator checklist.

## Exclude Device Bias

**Concurrent host access to HDM while the device uses Device Bias can hard-reset the server.** This rig lacks a complete software handoff that excludes host accesses, cleans caches, drains outstanding traffic and verifies the return of ownership. A setup flush or a final device flush alone cannot establish that handoff.

Keep `d2h_bypass=0` for normal measurements. Exclude `d__hdm_db` and all Device Bias cases from campaigns, retries and automatic resume. Leave the probe refusal in place. Host Bias flush operations are separate. Do not change live decoders, address ranges, memory enable or bias with requests outstanding. Online HDM may have host users outside the experiment.

## If a run fails

Stop traffic and preserve the manifest, last output, image identity and management logs. Never automate a reset, PCI remove/rescan, reprogramming or retry in response to a timeout. A wedged controller may require a coordinated power cycle. After an unexplained reboot, inspect the BMC system event log first, for example with `sudo ipmitool sel list` where available. The kernel may have had no time to log the event. Earlier Device Bias resets appeared as DIMMA1 ECC reports on this system. That observation alone does not establish a DIMM fault or justify excluding socket 1.
