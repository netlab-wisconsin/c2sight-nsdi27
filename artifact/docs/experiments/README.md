# Find an experiment

[Manual](../../../README.md) · [Figure guide](../figures.md) · [Analysis](../analysis.md) · [Hardware precautions](../../hardware/README.md)

| What do you want to understand? | Start here | Paper |
| --- | --- | --- |
| Where does a request spend time, and what limits throughput? | [Paths and saturation](paths.md) | Figures 4, 5, 7, 9 and 13 |
| Which lines can the directories track, and what happens under pressure? | [Snoop filters and HitMe](filters.md) | Figures 6 and 10–12, Appendix A.6 |
| Does the slowdown follow the memory controller or the home agent? | [Memory and controls](memory.md) | Figures 8 and 14, Table 3 |
| How do we construct a state, count events or check a trace? | [Instrumentation](instrumentation.md) | Section 3, Tables 1, 2 and 4, Appendices A.4–A.5 |

Each page starts with a worked example and ends with the C and Python entries for that topic. Follow a link to the implementation notes or, where there are none, directly to the script. A dash means the experiment has no separate directory on that side. Several Python campaigns reuse probes from other rows.

Run examples from the repository root after [setup](../start.md). Building individual targets also requires the [development dependencies](../development.md). The offline examples use packaged inputs or test fixtures. For a new collection, read the [hardware precautions](../../hardware/README.md) first, then use the linked experiment's run instructions and check the options against your platform. Historical campaign logs, external tools and a configured rig may be required. Some supporting investigations have no paper panel.
