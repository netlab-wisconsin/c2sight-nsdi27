# CXL Cache-Coherence Test Platform — Design Overview

This is the **project background** for the CXL cache-coherence test stack. It is
meant to be read first, by anyone (human or agent) picking up work here, to
understand *what the project does and how the pieces fit together* — not the
register-level or function-level detail. For that, see the two companion specs:

- **[fpga_spec.md](fpga_spec.md)** — the FPGA/RTL side: BAR map, AVMM register
  contracts, AXI behaviour, FSM semantics. (Also the host's "access guide.")
- **[host_spec.md](host_spec.md)** — the host side: the C library, the CLI
  binaries, the standalone tests, and the Python matrix sweeper.

---

## 1. Purpose

The platform exists to **characterize CXL cache-coherence behaviour** between a
CPU host and a CXL device. We drive cache-line interactions from both sides — an
x86 host operation and a CXL device operation — in a controlled order, then
observe the coherence traffic and latency that result. By sweeping a matrix of
such interactions we build an empirical picture of how the link's DCOH
(device coherency engine) actually behaves: which host/device operation pairs
generate snoops, what cache-state transitions occur, and how long each costs.

The system under test is an **Intel Agilex 7 R-Tile CXL 1.1/2.0** FPGA presented
to a Sapphire Rapids host as a **CXL Type-2 device** (it has both a host-memory
cache and device-attached HDM). Our RTL is the CAFU (CXL Accelerator Functional
Unit) sitting on top of the vendor CXL IP.

---

## 2. System architecture

```
        HOST (x86, Sapphire Rapids)                 FPGA (Agilex 7, CXL Type-2)
 ┌───────────────────────────────────┐      ┌────────────────────────────────────┐
 │ python/experiments/coh_matrix/coh_matrix.py  (sweeper)    │      │            CAFU (our RTL)          │
 │        │ one subprocess per cell   │      │   ┌──────────────────────────────┐ │
 │        ▼                           │      │   │ avmm_arb  (BAR MMIO router)   │ │
 │ bin/coh_runner   (single cell)     │      │   │   ├─ avmm_test_reg            │ │
 │   ├─ host cache ops (load/store)   │      │   │   ├─ clst_monitor  ◄── snoops │ │
 │   ├─ traffic_generator driver ─────┼──┐   │   │   └─ traffic_generator ──┐    │ │
 │   ├─ clst_mon   (snoop counter) ◄──┼─ MMIO│   └──────────────────────────│────┘ │
 │   └─ cha_mon    (CHA uncore PMU)   │  │BAR │                  AXI-MM      ▼      │
 └───────────────────────────────────┘  │   │   ┌──────────────────────────────┐ │
        ▲ CXL.cache / CXL.mem snoops     │   │   │   Vendor CXL IP  (DCOH)       │ │
        └────────────────────────────────┼───┼──►│   host-mem cache + HDM cache  │ │
                  CXL link               PCIe   └──────────────────────────────┘ │
                                          (BAR)  └────────────────────────────────┘
```

The host and FPGA meet over the **CXL link**. Two access paths matter:

- **Control path (PCIe BAR / AVMM MMIO):** the host configures and reads the
  CAFU through a memory BAR. An on-chip arbiter (`avmm_arb`) decodes the BAR
  offset and routes to one of three slaves. All MMIO is 64-bit.
- **Coherence path (CXL.cache / CXL.mem):** the actual cache-line traffic. The
  host issues it with ordinary x86 instructions; the device issues it through
  the traffic generator, which emits CXL.cache D2H requests via the IP's DCOH.

Socket naming: **RS** = remote socket (socket 0); **LS** = local socket (socket 1
— the socket the CXL device and its HDM attach to).

---

## 3. FPGA side (CAFU)

Three AVMM slaves behind the arbiter, all detailed in **fpga_spec.md**:

| Slave               | Role |
|---------------------|------|
| `avmm_test_reg`     | BAR sanity / capability header — prove the MMIO path works end-to-end. |
| `clst_monitor`      | The **observer**. Snoops the CXL IP's four internal AXI-stream interfaces, captures every coherence beat into per-channel ring buffers on a shared timestamp, and exposes them (plus an H2D-snoop count) to the host. Has a global ingress filter so a sweep can watch just one PA range. |
| `traffic_generator` | The **device-side actor**. A configurable AXI manager that issues single-beat 64-byte reads/writes toward the CXL IP. A 4-bit *cache hint* per request tells the DCOH what coherence intent to express (RdCurr / RdShared / RdOwn / WOWrInvF / ItoMWr / flush / barrier …), which is how we make the *device* take a specific coherence action. |

The traffic generator is what turns a high-level "device read/write with this
cache state" into a concrete CXL.cache D2H opcode; the CLST monitor is what lets
us *see* the resulting snoops.

---

## 4. Host side

Two layers, detailed in **host_spec.md**:

- **`python/experiments/coh_matrix/coh_matrix.py`** — the sweeper. It enumerates matrix cells, spawns
  one `bin/coh_runner` per cell, parses its machine-readable output, retries
  (with a reset) on hangs, predicts the expected snoop count for each cell, and
  writes CSV.
- **`bin/coh_runner`** — the single-cell driver. One process owns a cell from
  buffer allocation to report, so the test buffer's physical address, the CLST
  filter, the CHA sampler, and the FPGA driver all share one address space.

Supporting libraries: x86 host cache primitives (`host_ops`), TSC timing
(`host_timer`), perf counters (`host_perf`), the two monitors (`clst_mon`,
`cha_mon`), the FPGA driver (`traffic_generator`), low-level PCIe/MMIO (`avmm`),
and discovery tools (DVSEC, PMON, HDM-node). Plus a set of standalone smoke /
diagnostic tests under `tests/smoke/`.

---

## 5. The coherence experiment

Each measurement is a **cell**: a host operation and a device operation run
against the same cache line in a controlled order. A cell is named by a 5-axis
tuple `ORDERING.DIRECTION.HOST_VAR.DEV_VAR.ORIGIN`:

| Axis        | Meaning                                            | Values |
|-------------|----------------------------------------------------|--------|
| `ORDERING`  | which op is first, "X after Y" convention          | `RAR` `RAW` `WAR` `WAW` |
| `DIRECTION` | who runs op 1                                      | `A` = host first, `B` = device first |
| `HOST_VAR`  | host cacheability                                  | `Hc` cacheable, `Hn` non-cacheable |
| `DEV_VAR`   | the device op + its cache hint                     | `RD_NC` `RD_SHARED` `RD_OWNED` `WR_NC` `WR_OWNED` `WR_NC_PUSH` |
| `ORIGIN`    | where the line lives                               | `host` (host DRAM) or `hdm` (device HDM) |

Sweeping the full product of these axes systematically exercises the host↔device
coherence interactions. `ORIGIN` matters because host-attached and HDM lines
take different paths through the DCOH; the host must also tag HDM requests
correctly (the *Target HDM* bit) or the IP wedges.

---

## 6. What we measure

Three instruments run around each cell:

- **CLST monitor (H2D snoops):** counts the host-to-device snoops the FPGA
  actually observes on the coherence path, filtered to the test buffer's PA
  range. This is the primary signal — `coh_matrix.py` predicts the expected
  count per cell from a device-cache-lifecycle model and flags deviations.
- **CHA uncore PMU:** Intel host-side coherence counters (snoops sent, directory
  lookups, TOR inserts) sampled per socket, to corroborate the FPGA-side count
  and localize where snoops are lost.
- **TSC timing:** nanosecond-accurate latency for each host op, plus the FPGA's
  own cycle count for each device op (read back from the traffic generator).

A cell also has a **dealloc phase** — a spaced CLFLUSH burst per touched line
followed by a read-back from memory — so we can drain the DCOH and confirm what
each interaction persisted, while attributing snoops to the test vs. cleanup
phase.

---

## 7. Where to go next

### Repo layout

Where each side lives (directories, not files — the detailed specs own the
file-by-file breakdown). The host C code is **four layers, and a layer may only
use the layers below it**; `include/` mirrors `src/`.

```
fpga/cxl_monitor/                  Quartus project for the FPGA image
  …/hardware_test_design/
      common/traffic_monitor/      our CAFU RTL: avmm_arb, clst_monitor,
                                   traffic_generator, *_pkg  (the rest of the
                                   tree is the Intel R-Tile CXL example design)

src/platform/                 L0   the host machine: plat_stats, plat_cpu,
                                   plat_mem, plat_msr, plat_pmon_cha,
                                   plat_cli, plat_report, plat_preflight
src/device/                   L1   the FPGA + CXL link: avmm,
                                   traffic_generator, clst_mon, hdm_discover
src/coherence/                L2   this project's experiment vocabulary:
                                   corner (naming), line_state (start-state
                                   construction, gated by its discriminator
                                   smoke test), instruments (WORK−IDLE window)
src/experiments/<name>/       L3   one directory per investigation, each with
                                   a four-section README.md
src/tools/                    L3   operating + diagnostic entry points
src/compat/                        superseded code a not-yet-migrated caller
                                   still links — never call it from new code
src/bandwidth/                     not yet migrated into experiments/

tests/unit/                        logic tests — no root, no FPGA
tests/smoke/                       hardware smokes — verdict in the exit code
tests/calibration/                 "what does this instrument measure?"

python/                            sweepers and analysis
doc/                               this overview + fpga_spec / host_spec /
                                   testing / build
bin/                               built host binaries
log/                               ALL experiment output goes here
```

### Detailed specs

| You want…                                          | Read |
|----------------------------------------------------|------|
| BAR offsets, register fields, AXI/FSM semantics    | [fpga_spec.md](fpga_spec.md) |
| Where code goes and how to add an experiment       | [../src/README.md](../src/README.md) |
| The host layers, the four contracts, the sweeper   | [host_spec.md](host_spec.md) |
| How to run the tests and re-verify the anchors     | [testing.md](testing.md) |
| Which document owns which experiment's results     | opened_issues/README.md |
| How to build the host binaries                     | [build.md](build.md) |

---

*CXL Cache-Coherence Test Platform — Peichen Guo (pguo36@wisc.edu).*
