# `cha_imc_bottleneck`

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

Can one home CHA feed a memory controller, or does the single-CHA path saturate first? For each of `IntraC`, `InterC`, `InterD`, and `InterCD`, the final experiment compares fixed-CHA/same-vs-different IMC and fixed-IMC/single-vs-spread CHA: eight panels total.

The code currently in this directory is the migrated schema-2 `InterC` implementation. It supports the four legacy placements `SS/SD/DS/DD`; path adapters and schema 3 for the other three paths remain tasks in the execution plan.

## How to run it

Only the legacy `InterC` compatibility path is runnable today:

```bash
make cha_imc_bottleneck_probe
./bin/cha_imc_bottleneck_probe --selftest
./bin/cha_imc_bottleneck_probe --dry-run \
  --rows SS,SD,DS,DD --rungs parked,unpaced \
  --out-dir /tmp/cha_imc_bottleneck_check
```

Do not launch a new hardware campaign until Tasks 2–6 of the plan are complete: the current binary still implements the old multi-rep `InterC` runner, not the four-path single-rep v3 matrix.

## Known blind spots

1. Current code and frozen data cover `InterC` only.
2. The cold-read path combines GDIR and DRAM service; it does not expose directory-bit latency.
3. `single` versus `spread` deliberately changes home-CHA parallelism, so throughput is not requester fairness.
4. Device paths may hit a TGEN structural ceiling before the home CHA and must then be reported inconclusive.
5. The legacy `gd_*` internal names and schema 2 are preserved to avoid rewriting validated logic and raw evidence; new path-neutral APIs belong to schema 3.
