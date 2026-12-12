# Trace model v1 inputs

[Developer guide](../artifact/docs/development.md) · [Model](../src/experiments/track_less_trace_sim/README.md) · [Builder](../python/experiments/track_less_trace_sim/build_profile.py)

The trace model explores counterfactuals. Its v1 parameters preserve earlier modeling choices. They must be interpreted separately from the final paper figures.

| Input | Interpretation |
|---|---|
| `author_2026-09-08_D9` | The original model assigns 22 ns to LLC, HitMe and RSF lookups. It reuses the SF lookup estimate. No independent per-structure timing is implied. |
| SF geometry | 2048 sets and 24 ways in the simplified v1 profile. Table 3 reports 25 ways. |
| Eviction destination | A near-home device eviction enters LLC. A far dirty victim goes to DRAM and a far clean victim to LLC. These are routing assumptions for this configuration. |
| Controller count | The checked profiles specify 32 CHAs and 8 iMC instances on each socket. Values are command-line parameters. |
| Time base | The profiles preserve physical ns from the 2.3 GHz counter conversion alongside the 2.4 GHz model clock. |
| ExtCmp | v1 uses the earlier 20 ns estimate. The paper figure uses 30 ns. |

The [input snapshots](../src/experiments/track_less_trace_sim/profiles/inputs/) come from the breakdown tables at revision `b5534180`, the commit containing the v1 profiles. Some original build-time digests differ from the committed snapshots. The generated module values and routes agree with the original profiles. The new BUILD files describe the packaged inputs.

To check both profiles in a temporary directory, run `python3 -m pytest tests/unit/test_tl_profile.py -q` from the project root. Raw trace collection additionally requires a compatible QEMU plugin. No original pilot trace directory is needed for this check.
