# Table 1 · Query and state planning

Run from the repository root. The default command uses only the Python standard library and takes about a second or less. It reads a coverage inventory and saved counter windows, then prints a JSON report without accessing any hardware or external logs.

```sh
python artifact/query.py
python artifact/query.py --pair S1.S0_M.CXL_R-shared S1.S0_E.CXL_R-shared
python artifact/query.py --pair S1.S0_M.CXL_R-nc S1.S0_M.CXL_R-shared
```

| Command | Demand cells | Changed field | Fixed fields |
| --- | --- | --- | --- |
| Default | D019, D025 | State M to E | LS home, RS holder, CXL requester, RdCurr |
| Second | D020, D026 | State M to E | LS home, RS holder, CXL requester, RdShared |
| Third | D019, D020 | Operation RdCurr to RdShared | LS home, RS holder, M, CXL requester |

LS is socket 1, where the device attaches. RS is socket 0. These examples use path 3. The [driver](../../python/experiments/cxl_corner_pmon_refresh/matrix.py) generates 84 demand cells. The query checks their identities and order against [coverage.csv](../../python/experiments/cxl_corner_pmon_refresh/coverage.csv), then selects two by exact driver name. The driver uses opcode-specific suffixes beyond the generic R/W vocabulary of [corner.h](../../include/coherence/corner.h).

This interface supports the 24 cells with M or E on the socket opposite home, for either home and all six demand opcodes. Each pair must differ in exactly one of the five fields. For example, the following command changes both state and operation and must exit with code 2.

```sh
python artifact/query.py --pair S1.S0_M.CXL_R-nc S1.S0_E.CXL_R-shared
```

## Check the preparation order

The Python plan describes the main matrix branches in [ccr_state_build](../../src/experiments/cxl_corner_pmon_refresh/ccr_state.c). Both begin with a flush and fence. The M construction uses the `dram` mode and stores from the holder socket. For E, the intended sole cacher loads from that socket. The separate `fwd` control adds a home store and falls outside this query.

To compare the descriptions against the [C planner](../../src/coherence/line_state.c), use the host build prerequisites in the [manual](../../README.md), including NUMA development headers. The [unit helper](../../tests/unit/line_state_plan_test.c) prints the operation order without constructing a line. The CLI requires a successful helper exit and a matching sequence for each selected arm. Expect `"c_plan_check": "passed"`. The pytest suite also checks that reversing a sequence fails.

```sh
make bin/line_state_plan_test
python artifact/query.py --check-c
python -m pytest -q artifact/test_query.py
```

## Replay and evidence boundary

The three examples above return `status=planned` and **`measurement_status=rejected`**. The [projection](../raw/query_windows.csv) contains 1,800 schema-v1 windows for the Phase C directory pass on S1 CHA 15, event `dir_lookup_snp`, segment `op`. Each cell has five blocks of 30 idle-before/work/idle-after triples and 2,400 completed operations. The [reducer](../../python/experiments/cxl_corner_pmon_refresh/reduce.py) subtracts the average idle rate scaled to work duration, retains signed differences and computes a 95% t interval over block ratios. Its separate `idle_per_op` field uses only idle-before counts.

| Cell | Triples outside the 5% duration tolerance | Historical quotable | Current quotable |
| --- | ---: | ---: | ---: |
| D019 | 3 | 1 | 0 |
| D025 | 5 | 0 | 0 |
| D020 | 10 | 1 | 0 |
| D026 | 6 | 0 | 0 |

A mismatch in either idle arm triggers `G_WINDOW_NULL` for the entire cell. D025 and D026 also fail `G_PRECISION`. The replay compares its results with the [historical summary subset](../raw/query_source.json) using the original six-decimal statistics, sample counts, interval classifications and gate flags. It preserves the old quotable flag separately. Even a `detected` interval fails admission here. All numerical outputs are diagnostics. No differential or mechanism claim follows.

Try an uncaptured pair to see `measurement_status=missing_data`.

```sh
python artifact/query.py --pair S1.S0_M.CXL_R-owned S1.S0_E.CXL_R-owned
```

The coverage inventory lists earlier campaigns independently. This replay cannot verify the realized states, validate other counters, or supply the controls for the [iMC comparison](analysis.md). Only maintainers with the original campaign need [project_query.py](../project_query.py). Run `python artifact/project_query.py log/cxl_corner_pmon_refresh/C_20260908/phaseC /tmp/query-projection` to rebuild the subset. The extractor checks a common pool and removes its physical address suffix. The replay restores constant fields in a temporary directory. Original log hashes document provenance and require the original files for verification.
