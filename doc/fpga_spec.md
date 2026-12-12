# Host Access Guide

How a host driver talks to the FPGA traffic-monitor / traffic-generator subsystem
over the CXL BAR.

All addresses below are **BAR offsets** (i.e. offsets inside the AVMM address
space exposed to the host). The full map is defined in
[avmm_arb_pkg.sv](../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/avmm_arb_pkg.sv).

Socket naming: **RS** = remote socket (socket 0); **LS** = local socket (socket 1
— the socket the CXL device and its HDM attach to).

## 1. Access Model

- All slaves sit behind an AVMM arbiter ([avmm_arb.sv](../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/avmm_arb.sv)).
- Data width: **64-bit** with 8-bit `byteenable`. The host can perform
  naturally-aligned 8/16/32/64-bit accesses; the byte enables must match.
- Every transaction is decoded by `decode_address()` in
  [avmm_arb_pkg.sv](../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/avmm_arb_pkg.sv#L68). Out-of-range accesses return 0
  and are silently dropped on write.
- Writes with `poison` asserted are ignored by every slave.

> **Traffic Generator — 64-bit accesses only.**
> Every register in the traffic generator is 64-bit and 8-byte aligned.
> The host **must** use 64-bit MMIO accesses (`avmm_mem_read64` /
> `avmm_mem_write64`). 32-bit accesses to 4-byte-offset addresses produce
> `byteenable = 0xF0`, which masks out bit[0] of `readdata` on reads and
> places the host's data in `writedata[63:32]` on writes — neither of which
> the FPGA logic expects. The result is that status bits always read back 0
> and control writes are silently dropped.

### Top-level BAR map

| Range                  | Size  | Slave             | Purpose                            |
|------------------------|-------|-------------------|------------------------------------|
| `0x0000_0000`–`0x0000_001F` | 32 B  | `avmm_test_reg`   | BAR sanity / capability header     |
| `0x0000_0080`–`0x0000_00FF` | 128 B | `clst_monitor`    | Global broadcast ctrl / status / shared timer |
| `0x0000_0100`–`0x0000_01FF` | 256 B | `clst_monitor`    | 4 × 64-byte per-channel data frames|
| `0x0000_0200`–`0x0000_02FF` | 256 B | `traffic_generator` | Traffic generator config + ctrl + self-report trace frame (§7.2) |
| `0x0000_0300`–`0x0000_03FF` | 256 B | `hdm_monitor`     | HDM-AXI DRAM access monitor (unified event trace, §7.1) |
| `0x0000_0400`–`0x0000_05FF` | 512 B | `traffic_generator` | Walker address banks, one per engine (§4.13) |

Anything outside these ranges is un-mapped. There are **four** arbiter slaves
(`decode_address()` in `avmm_arb_pkg.sv` → `NUM_SLAVES = 4`); the traffic
generator owns **two** disjoint ranges, `0x0200`–`0x02FF` and the walker banks
at `0x0400`–`0x05FF`. The second range exists because the first is full at
`0x02F8` (`TGEN_BSTAT_VAL`) and `0x0300`–`0x03FF` belongs to the HDM monitor.
A bitstream **without** the walker decodes `0x0400` as `SLAVE_NONE`: writes are
silently dropped and reads return 0, which is why the host must read
`TGEN_WALK_ID` before it trusts anything in that range (§4.13.2).

---

## 2. Test Register (`0x0000` – `0x001F`)

Implemented in [avmm_test_reg.sv](../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/avmm_test_reg.sv). Use it to prove the
BAR path works end-to-end before touching anything else.

| Offset   | Width | Access | Name              | Notes                                    |
|----------|-------|--------|-------------------|------------------------------------------|
| `0x0000` | 32    | RW     | `TEST_REG`        | Scratch register, masked write supported |
| `0x0008` | 64    | RO     | `EX_CAP_HEADER`   | Extended-capability header (constant)    |
| `0x0E00` | 64    | RO     | `ED_TERM`         | PF1 capability-chain terminator; only returns valid data when `config_access` is asserted by the platform shim |

**Smoke test**
```c
wr64(BAR + 0x0000, 0xDEADBEEFCAFEBABEull);
assert(rd64(BAR + 0x0000) == 0x00000000CAFEBABEull); // upper 32 bits are RAZ
```

---

## 3. CLST Monitor (`0x0080` – `0x01FF`)

Implemented in [clst_monitor.sv](../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/clst_monitor.sv). The monitor snoops the
four CLST AXI-stream interfaces (`axistd0`, `axistd1`, `axisth0`, `axisth1`)
and buffers every accepted beat into a per-channel ring buffer of depth
`RING_BUFF_SIZE = 1024`. Each channel has its own status register, data
registers, and beat handshake, but they share a **global control block**
and a **shared timestamp counter** so a single host write starts/stops all
four together and every captured beat is stamped on a common time base.

### 3.0 Global control block (`0x0080` – `0x00FF`)

Writing the global `CTRL` strobes all four per-channel state machines in
the same CSR cycle, so they come up together and the shared timer rolls
from `t=0`. Per-channel `CTRL` (`0x0100`+, §3.2) is still honored and
OR-merged with the global strobe, but the recommended way to drive a
capture is the global block.

| Offset   | Width | Access | Name                | Notes |
|----------|-------|--------|---------------------|-------|
| `0x0080` | 64    | WO     | `CLST_GLOBAL_CTRL`  | `[1:0]` command, same encoding as per-channel CTRL: `0=NOP`, `1=START`, `2=STOP`, `3=RESET`. Broadcast to all 4 channels. |
| `0x0088` | 64    | RO     | `CLST_GLOBAL_STATUS`| `[0]` `running` — set while any channel is capturing. |
| `0x0090` | 64    | RO     | `CLST_GLOBAL_TIMER` | `[47:0]` live snapshot of the shared 48-bit `st_clk` cycle counter (Gray-coded across the CDC, ~2 `st_clk` stale). |

The shared timer resets to 0 on global `START`/`RESET`, increments every
`st_clk` cycle while running, and is sampled into every beat at push time
(see `tdata_raw_hi[63:16]`, §3.1). Because all four channels share it, the
timestamps are directly comparable for global reordering. It is a 48-bit
counter and **wraps every 2⁴⁸ cycles** (~8 days at 400 MHz `st_clk`); a
capture longer than one wrap window can't be globally ordered by timestamp
alone. This same 48-bit timer is exported to the HDM and TGEN-trace monitors
(see §7), so all three event streams share one zeroed timeline.

To start a clean capture on all channels, issue one global `RESET`
followed by one global `START`:

```c
wr64(BAR + 0x0080, 3); // global RESET — flush ringbufs, zero timer + counters
wr64(BAR + 0x0080, 1); // global START — all 4 channels begin on the same edge
```

### 3.1 Per-channel address map

Channel index is encoded in `address[7:6]`. Stride between channels is 64 B.

| Channel | Base       | Source stream       |
|---------|------------|---------------------|
| 0       | `0x0100`   | `ip2cafu_axistd0`   |
| 1       | `0x0140`   | `ip2cafu_axistd1`   |
| 2       | `0x0180`   | `ip2cafu_axisth0`   |
| 3       | `0x01C0`   | `ip2cafu_axisth1`   |

Within each channel, all 8 registers are **64-bit, 8-byte aligned**. Use
`rd64` / `wr64` exclusively.

| Offset (from base) | Width | Access | Name                       | Notes |
|--------------------|-------|--------|----------------------------|-------|
| `+0x00`            | 64    | WO     | `CLST_MONITOR_CTRL`        | `[1:0]` command: `0=NOP`, `1=START`, `2=STOP`, `3=RESET` |
| `+0x08`            | 64    | RO     | `CLST_MONITOR_STATUS`      | `[2:0]` state · `[8]` `beat_valid` · `[63:32]` `beat_seq` |
| `+0x10`            | 64    | RO     | `tdata_raw_lo`             | `tdata[63:0]` |
| `+0x18`            | 64    | RO     | `tdata_raw_hi`             | `{ts[47:0], 8'h0, tdata[71:64]}` — `[7:0]` = `tdata[71:64]`, `[63:16]` = 48-bit shared cycle-counter timestamp |
| `+0x20`            | 64    | RO     | `dbq_data`                 | `{dbq_data_1, dbq_data_0}` |
| `+0x28`            | 64    | WO     | `CLST_BEAT_DONE`           | Host writes `1` to release current beat |
| `+0x30`            | 64    | RO     | `CLST_DBG_RB`              | Ring-buffer occupancy / full / empty / drop count |
| `+0x38`            | 64    | RO     | `CLST_DBG_FSM`             | FSM state / push count / pop count |

The packing of `dbq_data_0` / `dbq_data_1` (low and high 32 bits of the
`dbq_data` word) is defined in [clst_monitor_pkg.sv](../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/clst_monitor_pkg.sv):

```
dbq_data_0[ 8:0]  = tstrb
dbq_data_0[11:9]  = tdest
dbq_data_0[20:12] = tkeep

dbq_data_1[ 0]    = tlast
dbq_data_1[ 8:1]  = tid
dbq_data_1[16:9]  = tuser
```

### 3.2 Control commands (`+0x00`)

`CLST_MONITOR_CTRL` is write-only. The command is taken from the low two
bits of `writedata` whenever `byteenable[0]` is set. Writes with `poison`
asserted are ignored. The register itself does not hold state — the FSM
acts on the command immediately and the host cannot read it back.

| Command | Value | Effect |
|---------|-------|--------|
| `NOP`   | `0`   | No effect. Useful when the host wants to do a masked write of unrelated bits. |
| `START` | `1`   | Enter `RUNNING`. New AXI-ST beats start being pushed into the ring buffer. Ring buffer contents, `beat_seq`, and counters are **not** cleared. |
| `STOP`  | `2`   | Enter `IDLE`. New pushes are blocked, but the host can still drain whatever is already buffered. |
| `RESET` | `3`   | Enter `IDLE`, flush the ring buffer (1-cycle synchronous flush of head/tail pointers), clear the latched data registers, clear `beat_valid`, `beat_seq`, push/pop counters, and the overflow drop counter. Use this to recover from `OVERFLOW` or to start a clean capture. |

### 3.3 Status (`+0x08`)

`CLST_MONITOR_STATUS` is the only register the host needs to poll during a
capture.

| Bits     | Field        | Notes |
|----------|--------------|-------|
| `[2:0]`  | `state`      | `0=IDLE` · `1=RUNNING` · `2=OVERFLOW` · `3=ERROR` (reserved) |
| `[8]`    | `beat_valid` | `1` while a fresh beat is sitting in `tdata_raw_lo/hi` / `dbq_data` waiting for the host. |
| `[63:32]`| `beat_seq`   | Ring-buffer head pointer (equivalently the lifetime pop count). Increments by 1 each time the monitor latches a new beat into the data registers. Cleared by `RESET` only. |

`OVERFLOW` is set when a beat was offered to the ring buffer while the
buffer was full. The push is silently dropped, the running drop count in
`CLST_DBG_RB[31:24]` is incremented (saturating at `0xFF`), and pushes
remain blocked. The host can still pop everything in the ring buffer.
To resume capture, issue `RESET` (start clean) or `START` (resume; old
contents preserved).

### 3.4 Per-beat handshake (with sequence number)

The host must **never** trust `beat_valid` on its own — the bit takes a
cycle to clear after a `BEAT_DONE` write, and re-reading STATUS too
quickly can return the previous beat's state. Always pair it with
`beat_seq`:

1. The host has consumed all beats up to `last_seq` (initialized to `0`
   after a `RESET`).
2. Poll `STATUS`. A new beat is available iff `beat_valid==1` **and**
   `beat_seq != last_seq`.
3. Read `tdata_raw_lo`, `tdata_raw_hi`, `dbq_data`.
4. Record `last_seq = beat_seq` from the same status read.
5. Write `1` to `CLST_BEAT_DONE`. This clears `beat_valid` next cycle.
   The next pending ring-buffer entry is latched on the cycle after that,
   incrementing `beat_seq` by 1.

Duplicate `BEAT_DONE` writes, bus retries, and over-eager polling are all
harmless: the host only commits to data for a `beat_seq` it has not yet
processed.

#### Read loop (per channel)
```c
#define CLST_CH_BASE(ch) (0x0100 + (ch) * 0x40)
#define CLST_OFF_CTRL       0x00
#define CLST_OFF_STATUS     0x08
#define CLST_OFF_TDATA_LO   0x10
#define CLST_OFF_TDATA_HI   0x18
#define CLST_OFF_DBQ_DATA   0x20
#define CLST_OFF_BEAT_DONE  0x28

void clst_drain(int ch)
{
    uint32_t last_seq = 0;  // post-RESET value; treated as "nothing seen"

    wr64(BAR + CLST_CH_BASE(ch) + CLST_OFF_CTRL, 3); // RESET
    wr64(BAR + CLST_CH_BASE(ch) + CLST_OFF_CTRL, 1); // START

    for (;;) {
        uint64_t s = rd64(BAR + CLST_CH_BASE(ch) + CLST_OFF_STATUS);
        if (!(s & (1u << 8))) continue;             // beat_valid = 0
        uint32_t seq = (uint32_t)(s >> 32);
        if (seq == last_seq) continue;              // stale — device not yet advanced

        uint64_t lo  = rd64(BAR + CLST_CH_BASE(ch) + CLST_OFF_TDATA_LO);
        uint64_t hi  = rd64(BAR + CLST_CH_BASE(ch) + CLST_OFF_TDATA_HI);
        uint64_t dbq = rd64(BAR + CLST_CH_BASE(ch) + CLST_OFF_DBQ_DATA);

        last_seq = seq;
        wr64(BAR + CLST_CH_BASE(ch) + CLST_OFF_BEAT_DONE, 1);

        // Reassembled fields
        uint8_t  tdata_hi  = (uint8_t)(hi & 0xFF);
        uint32_t dbq0      = (uint32_t)(dbq & 0xFFFFFFFF);
        uint32_t dbq1      = (uint32_t)(dbq >> 32);
        (void)lo; (void)tdata_hi; (void)dbq0; (void)dbq1;
    }
}
```

> **Stop-and-drain.** After issuing `STOP`, keep running the loop until the
> ring buffer is empty (`CLST_DBG_RB[17] = 1`) and no new beats appear.
> Pops are allowed in any state, so the host can drain at its own pace.
>
> **Recovering from overflow.** If `STATUS[2:0] == 2`, drain the buffer
> until empty, then either issue `START` to resume or `RESET` for a clean
> restart. Inspect `CLST_DBG_RB[31:24]` for the saturating drop count and
> back-pressure your polling loop if it keeps climbing.

### 3.5 Debug registers

`CLST_DBG_RB` (`+0x30`):

| Bits     | Field                   | Notes |
|----------|-------------------------|-------|
| `[10:0]` | `occupancy`             | Current fill level (0 .. `RING_BUFF_SIZE`). |
| `[16]`   | `full`                  | Ring buffer is full. |
| `[17]`   | `empty`                 | Ring buffer is empty. |
| `[31:24]`| `overflow_drop_count`   | Saturating count of pushes dropped due to overflow. Cleared only by `RESET`. |

`CLST_DBG_FSM` (`+0x38`):

| Bits     | Field          | Notes |
|----------|----------------|-------|
| `[2:0]`  | `state`        | Same encoding as `STATUS[2:0]`. |
| `[31:8]` | `push_count`   | Lifetime count of successful pushes into the ring buffer. Cleared only by `RESET`. |
| `[63:32]`| `pop_count`    | Lifetime count of pops into the data registers; equal to `beat_seq` after the most recent `RESET`. |

### 3.6 Global register block (`0x0080` – `0x00FF`)

A separate register block broadcasts control to all 4 channels and holds the
shared timer and the global ingress filter. All registers are 64-bit, 8-byte
aligned.

| Offset   | Width | Access | Name                       | Notes |
|----------|-------|--------|----------------------------|-------|
| `0x0080` | 64    | WO     | `CLST_GLOBAL_CTRL`         | `[1:0]` command (`0=NOP`,`1=START`,`2=STOP`,`3=RESET`), broadcast to every channel in one CSR cycle so they move in lockstep and the shared timer rolls from `t=0`. |
| `0x0088` | 64    | RO     | `CLST_GLOBAL_STATUS`       | `[0]` running (any channel capturing). |
| `0x0090` | 64    | RO     | `CLST_GLOBAL_TIMER`        | Live 48-bit shared `st_clk` cycle counter (CDC'd). |
| `0x0098` | 64    | RW     | `CLST_GLOBAL_FILT_CTRL`    | `[0]` `addr_filter_en` · `[1]` `noise_filter_en`. |
| `0x00A0` | 64    | RW     | `CLST_GLOBAL_FILT_START`   | `[51:0]` window start — a 64 B-aligned **byte** address compared against `tdata[51:0]` (low 6 bits ignored). |
| `0x00A8` | 64    | RW     | `CLST_GLOBAL_FILT_LEN`     | `[31:0]` window length in **cache lines**. |

#### Ingress filter

The filter is **global** (one config, applied to all 4 channels) and runs in the
`st_clk` domain at push time, so dropped beats never enter the ring buffer.
A beat is **captured** iff:

```
(addr_filter_en == 0  OR  start <= byte_addr < start + len*64)
AND
(noise_filter_en == 0  OR  NOT (ip_orig == Invalid AND ip_final == Invalid))
```

- **Address filter** — `byte_addr` is `tdata[51:0]`. The window is
  `[FILT_START, FILT_START + FILT_LEN*64)` in bytes.
- **Noise filter** — drops beats where the IP cache was uninvolved
  (`ip_orig == ip_final == Invalid`). This covers host→HDM notification beats
  *and* the all-zero null beats (a strict subset).
- Both filters **default off** at reset, so an unconfigured monitor captures
  everything exactly as before.
- **Filtered beats are not overflow drops** — they are discarded silently and do
  not increment `CLST_DBG_RB[31:24]` or set `OVERFLOW`.
- **Program before START.** The config crosses into `st_clk` via a toggle
  handshake; writing the registers before `CLST_GLOBAL_CTRL=START` guarantees
  the filter is live for the first captured beat. Registers read back for
  verification. (Reconfiguring while running is safe but takes effect a few
  `st_clk` cycles later.)

The host helper `clst_set_filter()` (see [clst_monitor_host.h](../include/device/clst_monitor_host.h))
writes `START`, then `LEN`, then `CTRL` (enables last). The `clst_monitor` CLI
exposes it via `--filter-addr` / `--filter-size` (bytes; size is rounded up to
whole cache lines) and `--noise-filter`.

---

## 4. Traffic Generator (`0x0200` – `0x02FF`)

Implemented in [traffic_generator.sv](../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/traffic_generator.sv). It is a
configurable AXI manager that issues back-to-back single-beat 64-byte
reads or writes towards the CXL IP. Outstanding requests are bounded
only by AXI `*ready` backpressure from the CXL IP subordinate.

### 4.1 Register map

All registers are **64-bit and 8-byte aligned**. Use `rd64` / `wr64` exclusively.
From [traffic_generator_pkg.sv](../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/traffic_generator_pkg.sv):

| Offset   | Width | Access | Register             | Purpose |
|----------|-------|--------|----------------------|---------|
| `0x0200` | 64    | RW     | `TGEN_ADDRESS`       | Task starting address (64-bit byte address) |
| `0x0208` | 64    | RW     | `TGEN_PATTERN`       | Initial 64-bit write pattern; replicated ×8 to fill the 512-bit data beat |
| `0x0210` | 64    | RW     | `TGEN_PATTERN_DELTA` | Added to the pattern after each write request |
| `0x0218` | 64    | RW     | `TGEN_MODE`          | `[3:0]` issue-mode bits, see §4.6. Default 0 = parallel, no fence. |
| `0x0220` | 64    | RW     | `TGEN_TIMES`         | `[31:0]` Number of requests to issue (>= 1). In `pressure_wrap` mode this is instead the **active-set size** `n_addrs`, see §4.12 |
| `0x0228` | 64    | RW     | `TGEN_STRIDE`        | `[31:0]` Address increment per request, in bytes (typically 64) |
| `0x0230` | 64    | RW     | `TGEN_CACHE_HINT`    | `[11:0]` see below |
| `0x0238` | 64    | RW     | `TGEN_RATE`          | `[31:0]` per-engine issue-rate cap (offered load), see §4.10. `0` = unpaced |
| `0x0240` | 64    | RW     | `TGEN_CMD`           | `[2:0]` command kind, see §4.11. Write enqueues it with the current config regs as payload. Reads back `[2:0]` last kind, `[8]` still queued |
| `0x0248` | 64    | RO     | `TGEN_P0_STATUS`     | Port-0 completion, same layout as `TGEN_LAST_TASK_DONE` |
| `0x0250` | 64    | RO     | `TGEN_P0_COUNTERS`   | `[63:32]` resp_counter · `[31:0]` req_counter, port 0 |
| `0x0258` | 64    | RO     | `TGEN_P0_CURR_ADDR`  | Port-0 allocation cursor |
| `0x0260` | 64    | RW     | `TGEN_PRESSURE_OPS`  | `[31:0]` pressure op limit; `0` = run until stopped. Only read when `TGEN_MODE[3]` is set, see §4.12 |
| `0x0280` | 64    | RW     | `TGEN_DATA_FRAME_VALID` | `[0]` Host writes `1` to launch the task |
| `0x0288` | 64    | RO     | `TGEN_DEVICE_READY`  | `[0]` `1` while the task FSM is in `TASK_IDLE` and able to accept a new task |
| `0x0290` | 64    | RO     | `TGEN_LAST_TASK_DONE`| `[2:0]` status · `[3]` cycles_ovfl · `[63:32]` last_task_cycles, see §4.3 |
| `0x0298` | 64    | RW     | `TGEN_TASK_DONE_ACK` | `[0]` Host writes `1` to acknowledge and clear completion |
| `0x02A0` | 64    | RO     | `TGEN_DBG_STATE`     | Task FSM internal state snapshot, see §4.8 |
| `0x02A8` | 64    | RO     | `TGEN_DBG_COUNTERS`  | `[63:32]` resp_counter · `[31:0]` req_counter |
| `0x02B0` | 64    | RO     | `TGEN_DBG_CURR_ADDR` | Current AXI address being issued |
| `0x02B8` | 64    | RO     | `TGEN_DBG_AXI_CHAN`  | Live AXI handshake snapshot, see §4.8 |
| `0x02C0` | 64    | RW     | `TGEN_SOFT_RESET`    | `[0]` Host writes `1` to reset FSM and counters; self-clears next cycle, see §4.9 |

`TGEN_CACHE_HINT` layout (12 bits used):
- `[3:0]`  — phase-1 hint, forwarded into `axi1_a{r,w}user[3:0]`
- `[4]`    — direction: `0` = read task, `1` = write task
- `[5]`    — `do_followup_rd`: in a write task, after the write phase
             completes, automatically issue a single read at `cfg_address`
             using `[11:8]` as the read hint, and time the whole sequence
             end-to-end. **Only honored when `[4]=1` and `TGEN_TIMES==1`**;
             silently treated as a plain write otherwise. See §4.5 *Write-read mode*.
- `[6]`    — `target_hdm`: forwarded to `a{r,w}user[5]` (Target HDM, per
             Intel R-Tile CXL IP UG §2.2.2.4). `0` = host-attached memory;
             `1` = address falls inside the device's HDM range. **Required
             for HDM PAs** — see hdm_wedge_issue.md.
- `[7]`    — `d2h_bypass` (D2HReq control): forwarded to `a{r,w}user[4]`.
             `0` = host bias (the historical hard-wired value), `1` = bypass
             the host so the device resolves coherence locally. **Only
             meaningful for HDM PAs**, and the RTL does not check that — see
             the device-bias note below §4.5.
- `[11:8]` — follow-up read hint, forwarded to `aruser[3:0]` during the
             read phase of a write-read task. Ignored when `[5]=0`.

All config registers are masked by `byteenable`, so partial writes work.

Two more register groups belong to this slave and are documented separately
because they are per-engine rather than shared: the batch-stats counter file
(`TGEN_BSTAT_CTRL` `0x02E8` / `_SEL` `0x02F0` / `_VAL` `0x02F8`, see
`host_spec.md` §2) and the **walker address banks** at `0x0400`–`0x05FF`
(§4.13), which replace `TGEN_ADDRESS + i*TGEN_STRIDE` with an XOR-affine
address family.

### 4.2 Launching a task

1. Poll `TGEN_DEVICE_READY` until it reads `1`.
2. Program `TGEN_ADDRESS`, `TGEN_PATTERN`, `TGEN_PATTERN_DELTA`,
   `TGEN_TIMES`, `TGEN_STRIDE`, `TGEN_CACHE_HINT`.
3. Write `1` to `TGEN_DATA_FRAME_VALID`. The generator's task FSM moves
   `TASK_IDLE → TASK_EXEC_REQ` on the next cycle; `TGEN_DEVICE_READY` drops to `0`.
4. Poll `TGEN_LAST_TASK_DONE` until it is non-zero.
5. Inspect the status code (§4.3).
6. Write `1` to `TGEN_TASK_DONE_ACK`. This clears both `LAST_TASK_DONE`
   and `DATA_FRAME_VALID`, and the task FSM returns to `TASK_IDLE`.
7. (Optional) go to step 1 for the next task.

```c
#define TGEN  0x0200
static inline bool tgen_ready(void)   { return rd64(BAR+TGEN+0x88) & 1; }
static inline uint8_t tgen_status(void){ return rd64(BAR+TGEN+0x90) & 0x7; }

void tgen_run_write(uint64_t addr, uint64_t pat, uint64_t dpat,
                    uint32_t times, uint32_t stride, uint8_t hint4)
{
    while (!tgen_ready()) {}
    wr64(BAR+TGEN+0x00, addr);
    wr64(BAR+TGEN+0x08, pat);
    wr64(BAR+TGEN+0x10, dpat);
    wr64(BAR+TGEN+0x20, times);
    wr64(BAR+TGEN+0x28, stride);
    wr64(BAR+TGEN+0x30, (1u << 4) | (hint4 & 0xF));   // bit4=1 → write
    wr64(BAR+TGEN+0x80, 1);                            // DATA_FRAME_VALID

    uint8_t st;
    while ((st = tgen_status()) == 0) {}               // wait for completion
    wr64(BAR+TGEN+0x98, 1);                            // ACK
    if (st != 0x1) fprintf(stderr, "tgen error 0x%x\n", st);
}
```

For a read task, clear bit[4] of `TGEN_CACHE_HINT`. The pattern / delta
registers are ignored on reads.

### 4.3 Task status encoding

`TGEN_LAST_TASK_DONE` packs three fields:

| Bits      | Field             | Notes                                                                                                                  |
|-----------|-------------------|------------------------------------------------------------------------------------------------------------------------|
| `[2:0]`   | `status`          | 3-bit completion code, see table below                                                                                  |
| `[3]`     | `cycles_ovfl`     | `1` if `last_task_cycles` saturated at `0xFFFFFFFF`. Treat the cycle field as unreliable when this is set.              |
| `[63:32]` | `last_task_cycles`| FPGA-side cycle count for the most recent task. Counts PLD-clock cycles from `TASK_IDLE → TASK_EXEC_REQ` to the final  `TASK_WAIT_RESP → TASK_DONE/ERROR` transition (inclusive of the follow-up read phase). Convert to ns with `cycles * 1e9 / TGEN_TIMER_HZ`. |

The 3-bit `status` field encoding comes from [traffic_generator_pkg.sv](../fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/traffic_generator_pkg.sv#L33):

| Value  | Meaning                                                        |
|--------|----------------------------------------------------------------|
| `3'b000` | `TASK_INVALID` — no task, or currently running              |
| `3'b001` | `TASK_SUCCESS` — all `TIMES` responses came back `OKAY`      |
| `3'b010` | `TASK_STOPPED` — a graceful `STOP_BOTH` ended the run (§4.11); in-flight responses were drained |
| `3'b011` | `TASK_REFUSED` — the launch guard rejected the config before any request was issued (§4.12, §4.13.7) |
| `3'b101` | Error: `SLVERR` on a b- or r-response (`{2'b10, 1'b1}`)      |
| `3'b111` | Error: `DECERR` on a b- or r-response (`{2'b11, 1'b1}`)      |

Error codes are built as `{bresp_or_rresp[1:0], 1'b1}` — bits [2:1] carry the
original AXI response, and bit[0] = 1 flags an error *except* for the two
non-AXI terminuses `TASK_SUCCESS` and `TASK_REFUSED`, which the aggregation
function excludes by name (`tgen_agg_status()`). The first erroneous
response aborts the task; any later responses are drained but ignored.

Both `status` and `last_task_cycles` are cleared on `TGEN_TASK_DONE_ACK`,
so a host reading this register after the ACK gets `0` — and so a stale
cycle count can never accompany a `TASK_INVALID` status.

```c
// Atomic readback recipe (matches what tgen_run_timed does internally)
uint64_t v;
rd64(BAR + 0x0290, &v);
uint8_t  status = v & 0x7u;
int      ovfl   = (v >> 3) & 0x1u;
uint32_t cycles = (uint32_t)(v >> 32);
double   ns     = (double)cycles * 1e9 / 500e6;   // assumes 500 MHz PLD
```

### 4.4 Task semantics and constraints

- **Burst length** is fixed at 1 beat (`awlen = arlen = 0`), **size**
  is 64 B (`awsize = arsize = 3'b110`). `TGEN_STRIDE` should normally be
  `64` — anything else will create overlapping or gapped accesses.
- Pattern replication: `wdata = {8{cfg_pattern}}` on every write, then
  `cfg_pattern += cfg_pattern_delta`. Set `pattern_delta = 0` for a
  constant pattern, or `0x40` for an incrementing-per-cacheline pattern.
- AXI IDs increment from 0 at the start of every task. Outstanding
  concurrency is bounded only by the CXL IP's AXI `*ready` backpressure.
  Don't issue a new task until the previous one is acknowledged.
- `awuser`/`aruser` carry `{cache_hint[6], cache_hint[7], cache_hint[3:0]}` —
  `[3:0]` is the DCOH cache hint, `[4]` (D2HReq control) comes from
  `TGEN_CACHE_HINT[7]`, `[5]` (Target HDM) comes from `TGEN_CACHE_HINT[6]`.
  See §4.5 for the hint encoding, the Target-HDM note and the device-bias note.
- `wstrb` comes from the per-port `TGEN_PW_WSTRB` bank (§4.14) on images that
  carry `TGEN_PW_ID`; it resets to all-ones, and before the 2026-09-10 RTL it
  was hard-wired to all-ones (full-line writes only).

### 4.5 Cache hint encoding (`aruser[3:0]` / `awuser[3:0]`)

The low 4 bits of `TGEN_CACHE_HINT` are forwarded verbatim to the CXL IP as
`aruser[3:0]` on read tasks and `awuser[3:0]` on write tasks. The CXL IP
(DCOH) uses this value to decide what D2H request to issue, whether to
allocate or evict a line in the DCOH cache, and what final cache state to
land in. The encoding is defined by the Intel Agilex 7 R-Tile CXL 1.1/2.0
FPGA IP User Guide, §2.2.2.1 "DCOH Cache Hints" and §2.2.2.2 "Extended
Operations".

> The CXL IP DCOH contains a *host memory cache* (for Type 1/2 devices)
> and, for Type 2, a *device memory (HDM) cache*. The hint describes the
> desired cache state for the request; it is not a guarantee of what the
> link will actually do (e.g. a hit in a compatible state won't change
> state).

#### Read hints — `aruser[3:0]` (set bit[4]=0 in `TGEN_CACHE_HINT`)

| Hint      | Name              | DCOH-miss behaviour                                       | DCOH-hit behaviour                                        |
|-----------|-------------------|-----------------------------------------------------------|-----------------------------------------------------------|
| `4'b0000` | Non-cacheable     | Issue `RdCurr` D2H; data is **not** stored in DCOH cache. | Line is **not** evicted; cache state is unchanged.        |
| `4'b0001` | Cacheable Shared  | Issue `RdShared` D2H; fill DCOH in **Shared** state.      | State unchanged.                                          |
| `4'b0010` | Cacheable Owned   | Issue `RdOwn` D2H; fill DCOH in **Exclusive/Modified**.   | E/M: unchanged. S: issue `RdOwn` upgrade → E/M on grant.  |

All other read-hint encodings are reserved.

#### Write hints — `awuser[3:0]` (set bit[4]=1 in `TGEN_CACHE_HINT`)

| Hint      | Name                 | DCOH-miss behaviour                                                                                           | DCOH-hit behaviour                                                                                  |
|-----------|----------------------|---------------------------------------------------------------------------------------------------------------|-----------------------------------------------------------------------------------------------------|
| `4'b0000` | Non-cacheable        | Issue `WOWrInv*` D2H (`WOWrInvF` full-line / `WOWrInv` partial). Line is **not** allocated in DCOH.           | Evict the line, then issue `WOWrInv*` D2H.                                                          |
| `4'b0001` | Cacheable Owned      | Issue `RdOwn*` D2H (`RdOwn` partial / `RdOwnNoData` full). On grant, store data in DCOH in **Modified**.      | E/M: store data, stay Modified. S: `RdOwn*` upgrade → Modified on grant.                            |
| `4'b0010` | Non-cacheable Push   | Full line: `ItoMWr` D2H (pushes line to host/LLC). Partial: `WrInv` D2H (main memory update, no host alloc).  | Evict the line first, then same `ItoMWr`/`WrInv` D2H as the miss case.                              |

Because this traffic generator hard-wires `wstrb = 64'hFFFFFFFFFFFFFFFF`,
only the **full-line** branches above apply in practice. Partial-line
behaviour is listed for reference only.

#### Extended operations (replace the write, no data beat sent)

Extended operations are encoded on `awuser[3:0]` and **replace** the
normal write; `TGEN_PATTERN` / `wstrb` / `wdata` are ignored. They all
produce a response on the B channel.

| Hint      | Operation                    | Effect                                                                                                          |
|-----------|------------------------------|-----------------------------------------------------------------------------------------------------------------|
| `4'b0011` | Write Barrier                | Stalls subsequent writes on the same AXI port until all prior writes complete. Ordering across ports needs CAFU-side fencing. |
| `4'b0100` | Flush single DCOH cache line | If `awaddr` hits the DCOH cache, evict it: `CleanEvictNoData` (S), `CleanEvict` (E), `DirtyEvict` (M).          |
| `4'b0101` | Flush entire DCOH host cache | Walk the whole host-cache partition and evict every line; stalls all AXI ports until done.                     |
| `4'b0110` | Flush entire DCOH device cache | Type 2 only. Walks the HDM cache; Modified lines are written back to HDM, S/E lines are dropped.             |

Reserved / unused encodings (`4'b0111` and up) must not be used.

#### `TGEN_CACHE_HINT` field summary

| Bit    | Field             | Notes                                                                                                              |
|--------|-------------------|--------------------------------------------------------------------------------------------------------------------|
| `[3:0]`| Phase-1 hint / ext op | Forwarded to `a{r,w}user[3:0]`. Tables above.                                                                  |
| `[4]`  | Direction         | `0` = read task (program `aruser[3:0]`), `1` = write task (program `awuser[3:0]`).                                |
| `[5]`  | `do_followup_rd`  | Write-read mode (§4.5 *Write-read mode*). Honored only when `[4]=1` and `TGEN_TIMES==1`; ignored otherwise.       |
| `[6]`  | `target_hdm`      | Forwarded to `a{r,w}user[5]` (Target HDM). `0` = host-attached, `1` = HDM. Must be set for any PA inside the device HDM range — see note below. |
| `[7]`  | `d2h_bypass`      | Forwarded to `a{r,w}user[4]` (D2HReq control). `0` = host bias, `1` = device bias. HDM only — see the device-bias note below. |
| `[11:8]`| Follow-up read hint | Picks `aruser[3:0]` for the read phase of a write-read task. Ignored when `[5]=0`.                              |

**When to set `target_hdm`.** Per Intel R-Tile CXL IP User Guide §2.2.2.4
*CAFU Memory Target*, the CAFU must inform the IP whether each request
targets host-attached memory or the device's HDM via `a{r,w}user[5]`.
Misdriving this bit wedges the DCOH MSHR (the request never gets a
response, the IP's CXL Reset cannot drain it, and only a power-cycle
recovers — see hdm_wedge_issue.md). The host
software is responsible for getting this right: set `target_hdm=1` for
any PA inside the device's HDM range (discoverable via `numa_alloc_onnode`
on the CPU-less node, or via the DVSEC FBRANGE / HDM-decoder window).

**When to set `d2h_bypass` (device bias).** The other CAFU user bit,
`a{w,r}user[4]` (D2HReq control), used to be hard-wired to 0 (host bias).
It is now driven from `TGEN_CACHE_HINT[7]`, so a task can run in device
bias — the device resolves coherence locally instead of asking the host.

This bit is **host-gated, not RTL-gated**, and the asymmetry is deliberate:
unlike `target_hdm`, a wrong `d2h_bypass` does not wedge the IP, so there is
nothing for the hardware to protect. The two rules the host owns are:

1. **HDM PAs only.** Device bias is meaningless for host-attached memory.
   Set bit 7 only after the same HDM-range proof that gates `target_hdm=1`,
   and set both bits together.
2. **Flush after every device-bias cell.** Call `tgen_ext_flush_dev()`
   before the host — or a later host-bias task — touches the same range.
   This is required *even when* the setup already did a `cold_hdm`
   pre-flush, because the residue is created by the timed run itself, not
   inherited from before it. (IP UG §2.2.2.3.)

The one rule the RTL *does* enforce is that `pressure_wrap` (§4.12) refuses
a launch with bit 7 set: pressure is host-attached by construction.

Confirm the bit actually took effect before trusting a device-bias run:
`TGEN_TRACE` reports the value driven onto `a{r,w}user[4]` as `d2h_bypass`
at packed bit `[60]`. Bring-up should prove it on a single serialized op
with the trace armed, not on a bandwidth sweep.

#### Quick recipes

```c
// Streaming read, no caching (e.g. DMA-style scan)
tgen_run_read(addr, times, 64, /*hint4*/ 0x0);   // aruser = 0000

// Warm the DCOH in Shared state
tgen_run_read(addr, times, 64, /*hint4*/ 0x1);   // aruser = 0001

// Ownership read (RFO) — landing in E/M
tgen_run_read(addr, times, 64, /*hint4*/ 0x2);   // aruser = 0010

// Cacheable write, line ends up Modified in DCOH
tgen_run_write(addr, pat, dpat, times, 64, /*hint4*/ 0x1); // awuser = 0001

// Non-cacheable push (full-line): update host LLC via ItoMWr
tgen_run_write(addr, pat, dpat, times, 64, /*hint4*/ 0x2); // awuser = 0010

// Flush a single DCOH line (no data beat; program TGEN_ADDRESS only)
// Set TIMES=1, STRIDE=0, CACHE_HINT = (1<<4) | 0x4
```

#### Write-read mode

A normal write task captures latency only up to the `B`-response — but on
this IP a `B` arrives as soon as the IP has *committed* the write into its
DCOH; the line may still be in flight to host memory (or pending a snoop)
when `B` fires, so `B`-time is not a faithful measure of when a subsequent
reader on the host side would actually observe the new value. To time the
*real* write-visibility latency, the traffic generator supports a
**write-read** mode: after the write phase, it issues a single 64-byte read
to the same address and stops the FPGA-side cycle counter on that read's
`R`-response.

**Enable** by setting bit `[5]` of `TGEN_CACHE_HINT` to `1`, and program
the read phase's hint in `[11:8]`:

```c
// Cacheable write (RdOwn → DCOH M), followed by RdShared timing the
// write→read visibility loop. cycles is in PLD-clock cycles.
tgen_status_t st;
uint32_t      cycles = 0;
tgen_run_write_read_timed(&h,
    /*addr*/    0x10000000ULL,
    /*pat*/     0xCAFEBABEDEADBEEFULL,
    /*wr_hint*/ TGEN_HINT_WR_OWNED,
    /*rd_hint*/ TGEN_HINT_RD_SHARED,
    &st, &cycles);
uint64_t ns = tgen_cycles_to_ns(cycles);
```

What the timer captures, end-to-end:

1. Write AW handshake (`awuser = wr_hint`).
2. DCOH RFO transaction on CXL.cache (e.g. `RdOwnNoData`).
3. Write data lands in DCOH in Modified state. `B` response.
4. Read AR handshake (`aruser = rd_hint`).
5. DCOH responds — for `RdShared` against an M-state line this downgrades
   the line and issues a `MemWr`/`MemRd*` over CXL.mem before returning data.
6. `R` response. **Timer stops here.**

Constraints and gotchas:

- **`TGEN_TIMES` must be 1.** If you set bit `[5]=1` with `TIMES>1` the
  hardware silently treats it as a plain N-write task (no follow-up).
- The write hint must be a real write hint (`0x0`/`0x1`/`0x2`); the IP
  will not honor `do_followup_rd` for extended ops (barrier, flush
  variants).
- The read hint can be any of the three read hints (`0x0` = `RdCurr`,
  `0x1` = `RdShared`, `0x2` = `RdOwn`). Choose based on what state
  transition you want to time.
- AXI IDs continue to free-run across the two phases — the read uses the
  next `awid`+1 / `arid` value after the write, so there's no unique-ID
  violation across phases.
- `last_task_cycles` is in the **PLD clock domain**. Convert to ns with
  `tgen_cycles_to_ns()` or `cycles * 1e9 / TGEN_TIMER_HZ`. Update
  `TGEN_TIMER_HZ` in `include/device/traffic_generator.h` if your synth report
  shows a different `cxl_appclk` frequency.

### 4.6 Issue mode (`TGEN_MODE` — `0x0218`)

Selects how requests within a single task are paced on the AXI port. The
register is sticky like the other cfg regs (each `tgen_run()` inherits it
until cleared) and is preserved across `TGEN_SOFT_RESET`. Default `0`
reproduces the original parallel, no-fence behavior.

| Bit  | Name                       | Effect                                                                                                                                                                                                 |
|------|----------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `[0]`| `TGEN_MODE_SERIALIZE`      | Gate every AR/AW until the prior response is in (`req_counter == resp_counter`). At most one outstanding request at a time. Disables IP-level MSHR parallelism so `last_task_cycles` reflects per-op latency rather than pipelined throughput. |
| `[1]`| `TGEN_MODE_FENCE_WRITES`   | After every committed user write (B received), inject one **Write-Barrier** extended op (`awuser[3:0]=4'b0011`, `target_hdm` mirrored) before the next normal write. Naturally serializes writes (you cannot meaningfully overlap a fence with the writes it bounds), so this bit implies write-side serialization regardless of bit `[0]`. **No effect on read tasks** — this IP has no read-barrier op. The barrier itself contributes to `last_task_cycles`. |
| `[2]`| **retired**                | Was `dual_port_en`. Superseded 2026-08-12 by the two independent engines of §4.11: a port is used by CONFIGuring and STARTing it, never by a mode bit. Left reserved rather than reused so an old host binary that still writes it is inert instead of selecting something else. |
| `[3]`| `TGEN_MODE_PRESSURE`       | **`pressure_wrap`** — autonomous active-set pressure. The engine reads `base + i*stride` and WRAPS after `TGEN_TIMES` entries instead of stopping, so `TGEN_TIMES` becomes the active-set *size* and `TGEN_PRESSURE_OPS` (`0x0260`) becomes the op count. Read-only, host-attached, single active set; every other combination is refused at launch. See §4.12. |

All four bits are **per engine**: they ride in the config packet, so port 1 and
port 0 can run different modes in the same batch.

The two bits compose: `SERIALIZE | FENCE_WRITES` is the slowest, strictest
mode — useful for isolating single-op latency in a long batch. For a pure
throughput baseline, leave the register at 0.

Implementation notes:

- The barrier op consumes one `awid` **on its own engine's allocator**, so a
  write task of `N` requests with fence-mode on advances that port's
  `current_id` by `2N − 1` (no fence after the final write). Well under the
  12-bit ID space.
- In write-read mode (`do_followup_rd`), the fence fires after the write
  phase B and before the read AR. There is no fence between the write and
  read.
- A barrier returning `bresp != OKAY` is treated the same as a normal write
  error and surfaces as `TASK_ERROR` in `LAST_TASK_DONE`.

```c
/* host side */
tgen_set_mode(h, 0);                                     /* parallel, no fence (default) */
tgen_set_mode(h, TGEN_MODE_SERIALIZE);                   /* one outstanding request      */
tgen_set_mode(h, TGEN_MODE_SERIALIZE                     /* per-write barrier            */
                | TGEN_MODE_FENCE_WRITES);
```

### 4.7 Supported CXL.cache D2H opcodes

The CAFU never selects a D2H opcode directly. It specifies a high-level
**intent** via the hint on `a{r,w}user[3:0]`, and the CXL IP's DCOH
translates that (together with the current DCOH cache state) into the
appropriate CXL.cache request. The documented CAFU interface exposes the
subset below. `RdAny`, `CLFlush`, and `CacheFlushed` already appear in
CXL 1.1; `WrCur` was then named CXL.cache `MemWr`.
Their absence from the CAFU command mapping is an interface limitation,
not a consequence of using CXL 1.1 / 2.0, and does not establish which
undocumented internal IP transactions can appear on the link.

#### D2H opcodes this IP can emit

| CXL.cache opcode     | Semantic         | How to trigger via `TGEN_CACHE_HINT`                                                                                                                    |
|----------------------|------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------|
| `RdCurr`             | Read             | Read task, hint `4'b0000` (Non-cacheable). Issued on a DCOH miss; no allocation.                                                                        |
| `RdShared`           | Read             | Read task, hint `4'b0001` (Cacheable Shared). Issued on a DCOH miss; fills DCOH in **S**.                                                               |
| `RdOwn`              | Read             | Read task, hint `4'b0010` (Cacheable Owned) on a miss or an **S→E/M** upgrade. Also issued by a write task with hint `4'b0001` on a partial-line miss or an S-state hit. |
| `RdOwnNoData`        | Read0            | Write task, hint `4'b0001` (Cacheable Owned), **full-line** miss. Requests ownership without data (we're overwriting the line anyway).                  |
| `ItoMWr`             | Read0-Write      | Write task, hint `4'b0010` (Non-cacheable Push), **full-line**. Pushes the line into the host's last-level cache.                                       |
| `WrInv`              | Write            | Write task, hint `4'b0010` (Non-cacheable Push), **partial-line**. Updates main memory, no host-cache allocation. Requires nonzero, non-full `TGEN_PW_WSTRB` and matching `TGEN_PW_ID` (§4.14). |
| `WOWrInv`            | Write            | Write task, hint `4'b0000` (Non-cacheable), **partial-line**. Select a nonzero, non-full strobe through the capability-gated bank (§4.14). |
| `WOWrInvF`           | Write            | Write task, hint `4'b0000` (Non-cacheable), **full-line**.                                                                                              |
| `CleanEvictNoData`   | Write            | Extended op `4'b0100` (Flush single) or `4'b0101` (Flush entire host cache), when the victim line is in **S**.                                          |
| `CleanEvict`         | Write            | Same as above, when the victim line is in **E**.                                                                                                        |
| `DirtyEvict`         | Write            | Same as above, when the victim line is in **M**. Carries the modified data back to the host.                                                            |

#### What the DCOH actually puts on the link, per hint

| Direction | `hint[3:0]` | Name                 | Possible D2H opcodes                                                                |
|-----------|-------------|----------------------|-------------------------------------------------------------------------------------|
| Read      | `0000`      | Non-cacheable        | `RdCurr` (miss) · nothing on hit                                                    |
| Read      | `0001`      | Cacheable Shared     | `RdShared` (miss) · nothing on hit                                                  |
| Read      | `0010`      | Cacheable Owned      | `RdOwn` (miss or S→E/M upgrade) · nothing on E/M hit                                |
| Write     | `0000`      | Non-cacheable        | `WOWrInvF` (full) / `WOWrInv` (partial); hit additionally evicts the line first     |
| Write     | `0001`      | Cacheable Owned      | `RdOwnNoData` (full-line miss) · `RdOwn` (partial-line miss or S→M upgrade) · none on E/M hit |
| Write     | `0010`      | Non-cacheable Push   | `ItoMWr` (full) / `WrInv` (partial); hit additionally evicts the line first         |
| Write     | `0011`      | Barrier (ext op)     | No CXL.cache D2H request is generated — barrier is internal to the CXL IP's AW pipeline. |
| Write     | `0100`      | Flush single line    | `CleanEvictNoData` (S) / `CleanEvict` (E) / `DirtyEvict` (M); nothing if the line is absent. |
| Write     | `0101`      | Flush entire host cache | A stream of the three `*Evict*` opcodes above, one per resident line.            |
| Write     | `0110`      | Flush entire device cache | Type-2 HDM cache walk; no host-facing D2H reqs are issued (dirty lines are written back to HDM directly). |

#### Protocol D2H requests without a documented CAFU command

- `RdAny` — no hint exposed.
- `WrCur` (CXL.cache `MemWr` in CXL 1.x/2.0) — no hint exposed.
  Its host-cache-hit update rule differs from `WOWrInv*`; these are not
  interchangeable operations.
- `CLFlush` — not exposed; flushes go through `CleanEvict*` / `DirtyEvict`
  via the Flush extended ops instead.
- `CacheFlushed` — a D2H request notifying the host that the device's
  caches are empty. It is not a response to a host-initiated flush.
  The guide describes per-line evictions for the CAFU whole-cache walk,
  but does not expose a command selecting this notification.

Sources: [CXL 1.1 specification](https://computeexpresslink.org/wp-content/uploads/2024/02/CXL-1.1-Specification.pdf),
Table 15 and §3.2.4; CXL 4.0 §3.2.4.2.12 (the `WrCur` rename);
Intel IP User Guide 763328, 2023-05-15, §2.2.2.1–2.

---

## 4.8 Debug Registers (`0x02A0` – `0x02B8`)

All four registers are read-only snapshots of live internal signals. Because
the task FSM is synchronous, a single read poll is sufficient when the
generator is stuck — the state won't change.

### `TGEN_DBG_STATE` — `0x02A0`

| `readdata` bits | Field          | Notes                                                  |
|-----------------|----------------|--------------------------------------------------------|
| `[2:0]`         | `task_state`   | `0`=IDLE · `1`=EXEC_REQ · `2`=WAIT_RESP · `3`=DONE · `4`=ERROR |
| `[3]`           | `is_write_task`| `1` = write task, `0` = read task                     |
| `[5:4]`         | `error_resp`   | AXI `bresp`/`rresp` that caused `TASK_ERROR`           |
| `[63:32]`       | `current_id`   | AXI ID of the last request issued (zero-padded to 32 b)|

### `TGEN_DBG_COUNTERS` — `0x02A8`

| `readdata` bits | Field          | Notes                                          |
|-----------------|----------------|------------------------------------------------|
| `[31:0]`        | `req_counter`  | Requests sent so far                           |
| `[63:32]`       | `resp_counter` | Responses received so far                      |

If stuck in `EXEC_REQ` with `req_counter = 0`, the CXL IP is not asserting
`awready`/`arready` (see `TGEN_DBG_AXI_CHAN`). If stuck in `WAIT_RESP` with
`req_counter = N` but `resp_counter < N`, the IP sent the requests but is not
returning completions.

### `TGEN_DBG_CURR_ADDR` — `0x02B0`

The 64-bit byte address currently being driven on `awaddr`/`araddr`. Use this
to verify the address is within the CXL-accessible window.

### `TGEN_DBG_AXI_CHAN` — `0x02B8`

| `readdata` bits | Signal          | Notes                          |
|-----------------|-----------------|--------------------------------|
| `[0]`           | `awready`       | Write address channel ready    |
| `[1]`           | `awvalid`       | Write address channel valid    |
| `[2]`           | `wready`        | Write data channel ready       |
| `[3]`           | `wvalid`        | Write data channel valid       |
| `[4]`           | `bready`        | Write response ready (always 1)|
| `[5]`           | `bvalid`        | Write response valid           |
| `[32]`          | `arready`       | Read address channel ready     |
| `[33]`          | `arvalid`       | Read address channel valid     |
| `[34]`          | `rready`        | Read data channel ready (always 1)|
| `[35]`          | `rvalid`        | Read data channel valid        |

> **Pair ordering.** Within each handshake pair, `*ready` is the *lower* bit
> and `*valid` is the higher bit — the same order the RTL concatenates them
> in `traffic_generator.sv`. Decode carefully when reading raw hex.

`awvalid=1, awready=0` while stuck in `EXEC_REQ` → CXL IP is applying
backpressure on the AW channel. `rvalid=1` or `bvalid=1` while in any state
→ a response is in flight but not yet consumed.

```c
uint64_t st  = rd64(BAR + 0x02A0);
uint64_t cnt = rd64(BAR + 0x02A8);
uint64_t adr = rd64(BAR + 0x02B0);
uint64_t axi = rd64(BAR + 0x02B8);

printf("state=%u write=%u err=%u id=%u\n",
       (uint32_t)(st & 0x7), (uint32_t)((st >> 3) & 1),
       (uint32_t)((st >> 4) & 0x3), (uint32_t)(st >> 32));
printf("req=%u resp=%u addr=0x%016llx\n",
       (uint32_t)(cnt & 0xFFFFFFFF), (uint32_t)(cnt >> 32), adr);
/* Format: AW=valid/ready, etc. *ready is the lower bit of each pair. */
printf("AW=%u/%u W=%u/%u B=%u/%u AR=%u/%u R=%u/%u\n",
       (uint32_t)((axi>>1)&1),  (uint32_t)(axi&1),
       (uint32_t)((axi>>3)&1),  (uint32_t)((axi>>2)&1),
       (uint32_t)((axi>>5)&1),  (uint32_t)((axi>>4)&1),
       (uint32_t)((axi>>33)&1), (uint32_t)((axi>>32)&1),
       (uint32_t)((axi>>35)&1), (uint32_t)((axi>>34)&1));
```

---

## 4.9 Soft Reset (`0x02C0`)

`TGEN_SOFT_RESET` is a self-clearing RW bit. Writing `1` resets:
- Task FSM → `TASK_IDLE`
- `req_counter`, `resp_counter`, `current_id`, `current_addr`, `current_pattern`
- `last_task_done` → `TASK_INVALID`
- `data_frame_valid`, `task_done_ack`, `error_resp`

**Config registers are preserved** (`TGEN_ADDRESS`, `TGEN_PATTERN`, etc.), so
the host can immediately re-launch the same task after clearing the stuck state.

The bit self-clears one cycle after the write; reading it back will return `0`.

> **In-flight responses.** Because `bready` and `rready` are hardwired to `1`,
> any AXI responses still in-flight at the time of the reset will arrive and be
> silently consumed. Before re-launching, poll `TGEN_DBG_AXI_CHAN` until both
> `bvalid` (bit 5) and `rvalid` (bit 35) are `0` — then it is safe to write
> `TGEN_DATA_FRAME_VALID`. (Bits 4 and 34 are `bready`/`rready`, which are
> tied to 1 and would never clear; the table in §4.8 has the canonical pairing.)

```c
// Recover from a stuck generator without rebooting
wr64(BAR + 0x02C0, 1);                          // assert soft reset

// Wait for in-flight AXI responses to drain (bvalid=bit 5, rvalid=bit 35)
while (rd64(BAR + 0x02B8) & ((1ull<<5)|(1ull<<35))) {}

// device_ready should now be 1; re-launch as normal
assert(rd64(BAR + 0x0288) & 1);
tgen_run_write(/* same args as before */);
```

---

## 4.10 Issue-rate cap (`TGEN_RATE` — `0x0238`)

An **upper bound on offered load**, so a bandwidth sweep can walk the request
rate as an independent axis and produce a saturation curve. Without it the
generator has exactly two operating points — open loop (as fast as the fabric
allows) and serialized (one outstanding op) — and neither can trace the curve
between them.

`[31:0]` holds a fixed-point token increment, not a rate in ops/s:

```
rate = PLD_CLK * inc / 2^24        inc = rate * 2^24 / PLD_CLK
```

At the 400 MHz PLD clock one token per cycle is `inc = 2^24` = 400 Mops/s, and
the resolution is 400e6/2^24 ≈ 23.8 ops/s. `inc = 0` disables pacing; the
engine is then bit-for-bit the unpaced engine. `inc` saturates at two tokens
per cycle (800 Mops/s) — one op per cycle per issue port is the structural
ceiling, so a larger value means "do not pace me" and is clamped rather than
truncated.

**It caps issue, not completion.** The token is spent when a request is
*presented*, never when its response returns, so outstanding-request
parallelism is untouched and the mode stays open-loop. This is the difference
between an offered-load throttle and a gap timer: a completion-armed gap
degenerates into serialize-with-gap and cannot generate a saturation curve.

**Each engine owns one bucket**, so `TGEN_RATE` is captured as part of that
port's CONFIG payload. The host reaches an aggregate target by splitting the
requested offered load across port 1 and port 0; for example 600 Mops/s can be
programmed as 300/300 or 400/200. The per-port `BSTAT` `ar_fire` counts remain
the port-balance witness, but the cap itself is not a shared allocator-side
bucket anymore.

Reading the result:

- **Never assume achieved == programmed.** The cap is an upper bound; the
  achieved rate is whatever the fabric grants. Always read it back from the
  batch stats as `BSTAT_BAT_OPS_ISSUED / BSTAT_BAT_CYCLES`. A row where
  achieved sits well below the cap *is* the result — it says the bottleneck is
  downstream of the generator.
- **The bound is `rate*T + 2`** over any window `T`, per engine. The bucket is
  two tokens deep, so an idle period releases at most two ops back to back.
- **`ar_stall` stays meaningful.** Pacing withholds `valid`; it does not stall
  against `ready`. So under a cap `BSTAT` `ar_stall` / `aw_stall`
  (`valid && !ready`) is still pure fabric backpressure, while `ar_valid`
  drops. Duty-cycle figures (`BAT_BUSY_CYCLES`) are low *by construction* on a
  capped row — do not read that as a drain artifact.
- The barrier op injected by `fence_writes` is not paced (it is not a user op).

**The cap is PER ENGINE**, so one port's ceiling is one token per cycle =
400 Mops/s, and an aggregate 0–800 Mops/s comes from splitting a total across
the two engines of §4.11 — never from one shared bucket. A value above one
token per cycle is clamped, not truncated.

---

## 4.11 Two engines and the command port (`TGEN_CMD` — `0x0240`)

The generator holds **two independent single-port issue engines**, one per
coherent AXI-MM port (`aximm1` = port 1, `aximm0` = port 0).
They share nothing: no index allocator, no address or pattern cursor, no task
count, no AXI ID allocator, no token bucket.
Each is a complete single-port issuer, so serialize, fence-writes, follow-up
read, the extended ops and the rate cap are all available on either port.

This replaces the 2026-08-10 shared-index dual-port allocator, which is
superseded — see the plan.
The measurement question it exists to answer is unchanged: **can both AXI-MM
ports together exceed the one-port ~400 Mops/s issue ceiling, and if a ceiling
remains, is it the CXL IP/DCOH front end rather than the generator?**

### Why a command port instead of a second register bank

The TGEN AVMM window is tight, so there is **one** host-visible config bank.
A write to `TGEN_CMD` enqueues a command carrying the *current* contents of
that bank as its payload:

| `[2:0]` | Command | Effect |
|---|---|---|
| `0` | `LAUNCH_LEGACY` | Config port 1 from the payload **and** start port 1 alone. This is what `TGEN_DATA_FRAME_VALID` enqueues; it is the pre-2026-08-12 ABI and every existing host tool takes it. |
| `1` | `CONFIG_P1` | Latch the payload as port 1's config and enable it for the next start. Issues nothing and produces **no** completion, so `TGEN_DEVICE_READY` never drops. |
| `2` | `CONFIG_P0` | The same for port 0. |
| `3` | `START_BOTH` | Start every enabled port on **one** `axi_clk` edge. |
| `4` | `STOP_BOTH` | Graceful: stop issuing, keep `rready`/`bready`, drain in flight, report `TASK_STOPPED` (`3'b010`). Accepted mid-run. |
| `5` | `RESET_BOTH` | Recovery: clear both engines' task state and completions, **preserve** the AXI ID allocators. `TGEN_SOFT_RESET` enqueues this. |

So a two-port batch is: program the config regs → `CONFIG_P1` → reprogram them
→ `CONFIG_P0` → `START_BOTH` → poll `TGEN_LAST_TASK_DONE`.
The enable set is consumed by the run it started, so every batch must re-arm
and a stale `CONFIG` can never leak into the next one.

`TGEN_WALK_CTRL` (§4.13) rides the same command packet and therefore follows
the same rule, with one wrinkle: the packet carries the CTRL of the bank the
command *names* — `CONFIG_P0` carries bank 0, and `CONFIG_P1`, `LAUNCH_LEGACY`
and the payload-ignoring `START`/`STOP`/`RESET` all carry bank 1. So the same
alternation that gives the two ports different `TGEN_MODE` / `TGEN_RATE` values
also gives them different walk configs.

### Why the start goes through the FIFO

All issue decisions live in `axi_clk`.
The CSR domain never drives a per-port enable, start, stop or rate: it enqueues
a packet, and the AXI-domain controller pops it and generates the pulses
locally.
That is what makes a two-port start **atomic** — there is no second control
path to skew against, so both engines see the same edge by construction rather
than by matching two CSR crossings' latencies.
The `tgen_axi_tb` P2 scenario asserts exactly this: both ports' first accepted
request lands on the same cycle.

### Address split for a bandwidth sweep

The RTL does **not** rebalance a slow port's work onto the other port; that is
deliberate, because the question is whether two ports produce more aggregate
bandwidth, not whether one task can be load-balanced at line granularity.
For one logical sweep of `N` ops at `base`/`stride`, program disjoint even/odd
streams so the union is exactly the old single-port walk:

```text
port 1: address = base,          times = ceil(N/2),  stride = 2*stride
port 0: address = base + stride, times = floor(N/2), stride = 2*stride
```

### Reading the result

`TGEN_LAST_TASK_DONE` carries the **aggregate** status (any error wins, then a
refusal, then a stop, then success) and port 1's cycle count; the historical
`TGEN_DBG_*` registers keep reporting port 1, and port 0 appears at
`TGEN_P0_STATUS` / `TGEN_P0_COUNTERS` / `TGEN_P0_CURR_ADDR` with the same
field layout. A port that was not enabled reports `TASK_INVALID`.

For the bandwidth verdict, **require both `ar_valid[p]` and `ar_fire[p]`** from
the per-port BSTAT channel banks:

- `ar_valid[p0]` high with `ar_fire[p0]` near zero is an **IP/front-end
  arbitration finding** — the generator offered traffic and the fabric refused.
- `ar_valid[p0]` near zero is an **RTL/configuration bug** — nothing was
  offered, so the row says nothing about the hardware.

Aggregate Mops/s must be computed from the shared global start/stop interval
(`BSTAT_BAT_CYCLES`), never by adding unrelated host timestamps.

### The one remaining guard

`START_BOTH` with **both** ports enabled while a unified trace is running is
refused with `TASK_REFUSED`.
The trace ring physically accepts one beat per cycle and two running engines
are two independent beat sources; refusing beats handing back a trace with
silent holes in it. A single-port run under a trace is unaffected.
Every other guard from the shared-allocator era is gone along with the shared
FSM it protected.

---

## 4.12 Active-set pressure (`TGEN_MODE[3]` + `TGEN_PRESSURE_OPS` — `0x0260`)

`pressure_wrap` turns the engine into an autonomous read antagonist: instead
of walking `TGEN_TIMES` addresses once and stopping, it walks an **active set**
of `TGEN_TIMES` lines and wraps back to `TGEN_ADDRESS` forever. This is the
device-side load for the co-run experiments — one engine hammering a chosen
working set while a host victim runs beside it.

Two registers change meaning when `TGEN_MODE[3]` is set:

| Register | Normal meaning | `pressure_wrap` meaning |
|---|---|---|
| `TGEN_TIMES` | number of requests | **active-set size** `n_addrs` (lines walked before wrapping) |
| `TGEN_PRESSURE_OPS` | *(unused)* | **op count**: `0` = run until stopped, `>0` = stop after exactly this many read responses |

`TGEN_ADDRESS` and `TGEN_STRIDE` keep their meanings, and `TGEN_RATE`
(§4.10) still caps offered load — pressure does **not** bypass pacing, so the
same token bucket sets the antagonist's intensity.

### Two run modes

- **Manual** (`PRESSURE_OPS == 0`) — the engine never completes on its own.
  It ends only through `STOP_BOTH` / `TGEN_SOFT_RESET` (terminus
  `TASK_STOPPED`, *not* `TASK_SUCCESS`) or an AXI error. The task
  cycle/op counters are not the instrument here: arm `BSTAT_CLEAR_ARM`
  before the launch, `BSTAT_SHUTTER` before the stop, and read the rate as
  `BSTAT_BAT_OPS_DONE / BSTAT_BAT_CYCLES`.
- **Finite** (`PRESSURE_OPS > 0`) — stops by itself after exactly that many
  read responses and reports the normal task result, so
  `TGEN_LAST_TASK_DONE[63:32]` (cycles) and `TGEN_DBG_COUNTERS` are exact.
  Treat `cycles_ovfl` as making the row unpublishable.

**Do not run manual pressure past ~5 s.** `req_counter` / `resp_counter` /
`task_cycle_counter` are 32-bit, and at the 400 MHz PLD clock they wrap at
about 10.7 s. The batch-stats counters are the wider instrument; the task
counters are not.

### Launch guard

V0 pressure is **read-only, host-attached, single active set**. A launch with
`TGEN_MODE[3]` set and any of the following is refused with `TASK_REFUSED`,
*before* any AR is issued and without advancing the bstat task-launch counter:

| Condition | Reason |
|---|---|
| `TIMES == 0` | empty active set |
| `STRIDE == 0` | one-line hammer is a different experiment |
| `STRIDE[5:0] != 0` | cache-line granularity only |
| `CACHE_HINT[4] == 1` | writes are not V0 |
| `CACHE_HINT[5] == 1` | follow-up read is unrelated to pressure |
| `CACHE_HINT[6] == 1` | HDM target is not V0 pressure |
| `CACHE_HINT[7] == 1` | device bias is HDM-only; pressure is host-target |
| `CACHE_HINT[3:0]` not in `{0,1,2}` | read hints only: `RdCurr`, `RdShared`, `RdOwn` |
| `MODE[0] == 1` | pressure needs open-loop overlap |
| `MODE[1] == 1` | write-fence mode is write-only |
| `MODE[2] == 1` | the retired bit must stay inert |
| `global_running == 1` | the trace ring cannot absorb indefinite pressure |

The trace row is stricter than §4.11's: a *single*-port pressure run is
refused under a running trace, where a single-port normal run is allowed.

Because a refusal is decided before `CTL_START`, `TASK_REFUSED` from a
pressure launch is always safe to retry after fixing the config — no reset,
no drain.

---

## 4.13 Walker — device-side (CHA × set) address banks (`0x0400` – `0x05FF`)

Each engine's address source can be switched from the stride cursor
(`TGEN_ADDRESS + i * TGEN_STRIDE`) to a **walker**: a counter driving a
constant AND-XOR tree, so the `i`-th address the engine consumes is

```
addr(i) = BASE ^ XOR_{ j < m, code(i)[j] } K_j        code(i) = gray ? i ^ (i >> 1) : i
```

i.e. it enumerates the **XOR-affine subspace** `BASE ⊕ span{K_0 … K_{m-1}}`.
That is exactly the shape of "every line in this 1 GiB window that homes to CHA
X and lands in set Y", so one launch can hammer one (CHA, set) bucket at full
issue rate instead of the host sending one single-line task per address.

**The RTL knows nothing about slice hashing or set indices.** It is handed a
base address and up to 16 basis masks and enumerates their span. Changing the
target structure (SF → LLC → HitMe) changes only the masks the *host* solves
for; no RTL changes. The methodology authority for the masks, the solver and
the experiment is
`doc/specs/done/2026-08-22-device-cha-set-walker-ds.zh.md`;
the host-side programming manual is
[`tgen_walker_host_guide.md`](tgen_walker_host_guide.md).

> **The one invariant.** The `i`-th address *consumed by a handshake* equals
> `plat_walk_addr(BASE, K, m, i, gray)` — the host's golden model. Every gate
> in the Verilator TB and every bring-up check on silicon comes back to it.

### 4.13.1 Bank layout

One bank per engine, `TGEN_WALK_BANK(p) = 0x0400 + 0x100 * p`, where `p` is the
same port index as `CONFIG_Pp` (`p = 1` is `aximm1`/legacy, `p = 0` is
`aximm0`). The CSR decodes the full offset, `bank = address[8]`, offset inside
the bank = `address[7:0]`. All registers are **64-bit, 8-byte aligned,
`rd64`/`wr64` only** — a 32-bit access produces `byteenable = 0xF0` and is
silently mangled, exactly as for the rest of the generator.

| Offset (from bank base) | Width | Access | Name | Notes |
|---|---|---|---|---|
| `+0x00` | 64 | RW | `TGEN_WALK_BASE` | `a0`, a byte address. The tree only rewrites `[51:6]`; `[63:52]` and `[5:0]` pass through from here, so the host must supply a 64 B-aligned base. **Sticky config.** |
| `+0x08 + 8*j`, `j = 0…15` | 64 | RW | `TGEN_WALK_BASIS_j` | `K_j`. Only `[51:6]` is stored; `[63:52]` and `[5:0]` are RAZ/WI — write `0xFFFF_FFFF_FFFF_FFFF` and it reads back `0x000F_FFFF_FFFF_FFC0`. **Sticky config.** |
| `+0x88` | 64 | RW | `TGEN_WALK_CTRL` | `[0]` `en` · `[1]` `gray` · `[3:2]` `run_mode` · `[8:4]` `m`; rest RAZ/WI. **Sticky config, and the one walker field that rides the command packet** (§4.11). |
| `+0x90` | 64 | WO | `TGEN_WALK_STEP` | Write `1` → one shadow step (toggle-synced into `axi_clk`). Reads back 0. |
| `+0x98` | 64 | RO | `TGEN_WALK_STATUS` | `[23:0]` `cnt` · `[24]` `en` · `[25]` `gray` · `[27:26]` `run_mode` · `[32:28]` `m`. The flags are the **engine's latched** view of CTRL, not the CSR bank's. |
| `+0xA0` | 64 | RO | `TGEN_WALK_ADDR_RB` | The last address consumed by a handshake — `addr(cnt − 1)`. `0` before the first handshake of a run. |
| `+0xA8` | 64 | RO | `TGEN_WALK_ACC` | Sequence digest, `ACC ← rotl1(ACC) ^ addr`, updated on every consumed address. Cleared by `start`, **not** by task completion. |
| `+0xB0` | 64 | RO | `TGEN_WALK_ID` | Capability constant, same value in both banks — see below. |
| `+0xB8`…`+0xD0` | 64 | RW/RO | `TGEN_PW_*` | **Partial write** — the AXI byte strobe and its witness. §4.14. |
| `+0xD8`…`+0xFF` | — | — | *reserved* | RAZ/WI. Held for a future multi-slot walker. |

Reset value of every writable register is 0, i.e. `en = 0`, which is bit-exact
legacy behaviour.

### 4.13.2 `TGEN_WALK_ID` — read this before anything else

```
[15:0] magic = 0x574B ("WK")   [23:16] version = 1   [31:24] NBASIS = 16
[39:32] KLO = 6                [47:40] KHI = 51      [55:48] CNT_W = 24
                          ⇒  TGEN_WALK_ID == 0x0018_3306_1001_574B
```

On a bitstream built before the walker, `0x0400` decodes to `SLAVE_NONE`: bank
writes vanish and every read returns 0. Nothing else in the bank can tell the
host that. So the contract is: read `TGEN_WALK_ID`, refuse all walker operation
unless the magic matches, and — as a second line of defence — read back
`BASE`/`BASIS`/`CTRL` after programming them and compare.

### 4.13.3 The address sequence

- `code(i) = gray ? i ^ (i >> 1) : i`. Gray order flips exactly one basis mask
  per step; binary order is available for a stream whose consumer wants the
  plain lexicographic enumeration. Both start at `code(0) = 0`, so `addr(0)`
  is always `BASE`.
- The counter is 24 bits and the tree sees only `code[m-1:0]`, so with
  `TIMES ≤ 2^m` every address in the family appears **exactly once** (a 25-line
  way probe is a legal prefix). With `TIMES > 2^m` the walk simply continues:
  lap `k` is the reflected Gray image of lap `k−1` (binary order repeats
  verbatim), i.e. still a permutation of the same family, so "hammer the family
  three times" is `TIMES = 3 * 2^m` with no pressure mode needed.
- `m = 0` is legal and degenerates to hammering the single line `BASE`.
- `TGEN_STRIDE` is **not** consulted for address generation while `en = 1`; the
  pressure guard still range-checks it, so the host should keep writing 64.
- `TGEN_ADDRESS` is likewise unused by the datapath (the engine runs from
  `TGEN_WALK_BASE`), but `TGEN_DBG_CURR_ADDR` and the trace readers show the
  live cursor, so program `TGEN_ADDRESS = BASE` anyway and the two views agree.
- **Pressure (`TGEN_MODE[3]`) composes.** `TGEN_TIMES` is the lap length and
  the wrap pulls the walker back to `cnt = 0` / `BASE`, so an active-set
  antagonist can walk a bucket instead of a stride run. `TGEN_PRESSURE_OPS`
  keeps its meaning (§4.12).

### 4.13.4 Run modes

`TGEN_WALK_CTRL[3:2]`:

| `run_mode` | Name | AXI | What advances a step | Terminates |
|---|---|---|---|---|
| `0` | `ISSUE` | real requests | the AR/AW+W handshake | `TIMES` / `STOP_BOTH` / AXI error — the normal FSM |
| `1` | `SHADOW_STEP` | **none** (`awvalid`/`wvalid`/`arvalid` clamped 0) | one host write to `TGEN_WALK_STEP` | after `TIMES` steps → `TASK_SUCCESS` |
| `2` | `SHADOW_FREE` | **none** | one per `axi_clk` cycle | same |
| `3` | reserved | — | — | refused at launch |

In a shadow run the step *is* the handshake and acknowledges itself
(`resp_hs := hs`), so `req_counter == resp_counter` at all times, `WAIT_RESP`
falls straight through, and completion / cycle count / bstat / ACK all behave
exactly as for a real task. Nothing reaches the wire, so no trace beat is
emitted and the rate cap is inert. That makes shadow mode the bring-up
instrument: it proves the hardware's address sequence against the host's golden
model **without** touching a single cache line.

**The STEP handshake.** `TGEN_WALK_STEP` is a pulse, not a queue: a step that
arrives while the engine is not in `EXEC_REQ`, or with no address in the slot,
is **dropped**. The host therefore polls rather than counts:

```
write TGEN_WALK_STEP = 1
poll  TGEN_WALK_STATUS[23:0] == k + 1      (timeout ~1 ms ⇒ failure)
read  TGEN_WALK_ADDR_RB                    (== addr(k))
```

`cnt` and `ADDR_RB` update on the same `axi_clk` edge, and an MMIO round trip
(≥ 500 ns) is orders of magnitude longer than the 8 ns `set_max_delay` bound on
the crossing, so the pair a host reads is always coherent.

### 4.13.5 The readback trio, and when it is valid

With the engine quiescent, all three hold exactly:

```
TGEN_WALK_STATUS[23:0] == req_counter                    (addresses actually consumed)
TGEN_WALK_ACC          == plat_walk_acc(req_counter)     (host golden digest)
TGEN_WALK_ADDR_RB      == plat_walk_addr(req_counter-1)
```

with no "modulo one in-flight op" caveat: the digest and the readback update on
the *consumption* handshake, never on the internal grant, so an address that a
graceful `STOP_BOTH` left granted-but-unissued is in none of them.

Lifetime: `start` clears `cnt`/`ADDR_RB`/`ACC`; **task completion does not.**
The internal `clear` that fires when the batch response is pushed deliberately
spares them, because it fires on the completion cycle — a readback cleared
there would already be zero by the time the host's MMIO read arrived. So the
valid window is "any time between completion and the next `START`", ACK
included.

> That same `clear` **does** zero the engine's live `req_counter` /
> `resp_counter`. Nothing is lost host-side: `TGEN_DBG_COUNTERS` and
> `TGEN_P0_COUNTERS` are CSR shadows latched from the completion packet, so the
> pairing to check after a run is `TGEN_WALK_STATUS[23:0]` against those
> snapshot registers — both describe the task that just ended.

The three registers count *every* consumed address, walker or stride; they are
the record of the last task, and `TGEN_WALK_STATUS[24]` (`en`) is what says
which kind of task it was.

> **Read them only while the port is quiescent.** They cross from `axi_clk` to
> the CSR domain unsynchronized and quasi-static by protocol (§4.13.9). A read
> during an `ISSUE` run returns a torn value — not an approximation, a value
> that never existed.

> **`ACC` is a weak witness on a *complete* family.** It is a 64-bit
> rotate-XOR digest, and over a full `2^m` walk it degenerates: at `m = 7` it
> can only be `0x0` or `0xFFFF_FFFF_FFFF_FFFF`, and for `m ≥ 8` it is
> identically `0x0` — in both code orders, for every `BASE` and every mask set.
> Always pair it with `cnt`, and when the digest is meant to discriminate, use
> a length that is not a multiple of 128 (`2^m − 1`, or the 25-line way-probe
> prefix). Derivation and numbers: host guide §6.

### 4.13.6 Programming order (contract, not advice)

`BASE` and the 16 `BASIS` registers cross into `axi_clk` as a quasi-static bus
and are latched by the engine **on `cfg_load` only** — the cycle the
`CONFIG_Pp` / `LAUNCH_LEGACY` packet pops out of the command FIFO. `CTRL`
arrives on that same packet. Hence:

```
(port idle) → write BASE, BASIS_0..15, CTRL → CONFIG_Pp (or DATA_FRAME_VALID) → START_BOTH
```

- Writing the bank **after** the `CONFIG` does not affect the armed task; it
  affects the next one.
- Write the bank only while that port is idle (its completion ACKed, or it has
  never launched).
- Two ports, two configs, one register bank: write `CTRL(1)` → `CONFIG_P1` →
  write `CTRL(0)` → `CONFIG_P0` → `START_BOTH`. `LAUNCH_LEGACY` takes bank 1.

**`walk_en` is sticky config**, in the same family as `TGEN_MODE`, `TGEN_RATE`
and `TGEN_PRESSURE_OPS`: it survives `TGEN_SOFT_RESET`, task completion and
process exit. A host driver must therefore write `TGEN_WALK_CTRL` on *every*
launch path — `0` when the task does not walk — so one process's leftover
`walk_en` cannot silently turn the next process's stride task into a walk.

### 4.13.7 Launch guard

`tgen_walk_launch_bad_s()` is OR'd into the existing
`tgen_cfg_launch_bad()`, and returns 0 whenever `walk.en == 0`, so the legacy
ABI cannot see it. A refused launch reports `TASK_REFUSED` (`3'b011`), issues
**no** AR/AW and does not advance the bstat task counter, so it
is always safe to fix the config and retry — no reset, no drain.

| Condition | Why |
|---|---|
| `m > 16` | only 16 basis registers exist |
| `run_mode == 3` | reserved encoding |
| `TGEN_CACHE_HINT[5]` (`do_followup_rd`) | the follow-up read re-reads `cfg_address`, which is not a member of the family |
| shadow (`run_mode != ISSUE`) **and** `TGEN_MODE[3]` **and** `TGEN_PRESSURE_OPS == 0` | a manual-pressure shadow run can never terminate |
| shadow **and** `TGEN_MODE[1]` (`fence_writes`) | the barrier waits for a `B` response that a shadow run never gets |
| *(inherited)* every `pressure_wrap` rule of §4.12 | unchanged — including `STRIDE`, so keep writing 64 |

### 4.13.8 What did not change

With `TGEN_WALK_CTRL = 0` the engine is **bit-exact** the pre-walker generator:
the stride arms of the address mux are the same code, and the S/P/R/B/W
scenario families of `tgen_axi_tb` are the regression proof. The walker adds a
second source for `next_addr` and three readback registers; laps, wraps,
budgets, stop, refuse, DONE, cycles, IDs, tracing, pacing and bstat are all
untouched.

### 4.13.9 Clock crossings

| Signal | Direction | Mechanism | Constraint |
|---|---|---|---|
| `wk_bank` (BASE + 16×46 b, per port) | CSR → AXI | quasi-static bus, sampled on `cfg_load` | `set_max_delay 8.0` in `constraints/cxltyp2_ed.sdc` |
| `walk.{en,gray,run_mode,m}` | CSR → AXI | rides the 384-bit command FIFO packet | covered by the existing FIFO |
| `walk_step_toggle[p]` | CSR → AXI | level toggle + `intel_std_synchronizer_nocut` + registered edge detect | same as the bstat toggles |
| `wk_rb` (cnt / cfg / addr_rb / acc) | AXI → CSR | quasi-static, host reads only when quiescent | `set_max_delay 8.0` |

Both new `set_max_delay` constraints are `set_max_delay`, **not**
`set_false_path`, for the bstat reason: a false path lets the fitter place
these anywhere and `TGEN_WALK_ACC` could return garbage with no STA violation.
**Open item:** the first clean STA run must confirm both collections are
non-empty — an empty collection constrains nothing and raises only Warning
332049.

### 4.13.10 Verification status (2026-08-22)

- **Verilator gate: PASS** —
  `fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/sim/traffic_generator/run_verilator.sh`,
  K-family 13/13 — golden-sequence equality in Gray and binary order, the 25-line
  prefix, pressure wrap over a family, `SHADOW_FREE` and `SHADOW_STEP` with
  zero AXI beats, the dropped idle STEP, the guard table, two-port coset split,
  bank-latched-at-CONFIG, `m = 0`, `TIMES > 2^m`, the legacy launch path, and a
  mid-walk `STOP` where `cnt == req_counter == AR count`.
- **Silicon: not yet.** No bitstream containing the walker has been compiled or
  flashed at the time of writing; the loaded image predates it. `TGEN_WALK_ID`
  is the discriminator (§4.13.2), and `traffic_monitor_pkg.sv` `TIMESTAMP` is
  `64'h2026_0822_0529` for the source that carries it.
- **Host software: not yet written.** The register mirror, the GF(2) solver and
  the bring-up ladder to implement are in
  [`tgen_walker_host_guide.md`](tgen_walker_host_guide.md).

---

## 4.14 Partial write — the AXI byte strobe (`0x04B8` / `0x05B8` …)

| `TGEN_CACHE_HINT[3:0]` | strobe = all ones | strobe with a byte clear |
|---|---|---|
| `WR_NC` (`0x0`) | `WOWrInvF` | **`WOWrInv`** |
| `WR_NC_PUSH` (`0x2`) | `ItoMWr` | **`WrInv`** |

**This is an opcode selector, not a payload knob.** `WrInv` updates main memory
and has none of `ItoMWr`'s host-cache push semantics, so a partial `nc_push`
write and a full one are two different flows, not two points on a byte-count
axis.

### 4.14.1 Registers

They live in the reserved tail of the per-port bank of §4.13.1, so
`TGEN_PW_x(p) = 0x0400 + 0x100*p + offset` with the same `p` as `CONFIG_Pp`.

| Offset | Width | Access | Name | Notes |
|---|---|---|---|---|
| `+0xB8` | 64 | RW | `TGEN_PW_WSTRB` | The strobe this port's next task drives on every non-barrier W beat. **Reset = all ones. Sticky config.** Byte-enable merged like every other config register. |
| `+0xC0` | 64 | RO | `TGEN_PW_WITNESS` | The strobe on this port's last non-barrier W **handshake** — what the wire carried, not what the host wrote. |
| `+0xC8` | 64 | RO | `TGEN_PW_ID` | Capability constant, same in both banks. See below. |
| `+0xD0` | 64 | RO | `TGEN_PW_PBEATS` | `[47:0]`: non-barrier W handshakes whose strobe was **not** all-ones. Free-running, survives `clear`; only a difference across a window is a measurement. |

```
TGEN_PW_ID:  [15:0] magic = 0x5057 ("PW")  [23:16] version = 1
             [31:24] witness present = 1
         ⇒   TGEN_PW_ID == 0x0000_0000_0101_5057
```

**Read `TGEN_PW_ID` before arming any mask.** On every image built before this
the offset is the walker bank's reserved tail: the write vanishes, the read
returns 0, and the engine keeps driving all-ones — so the task completes, the
op count is right, the latency is plausible, and the row is a FULL-LINE
`WOWrInvF`/`ItoMWr` filed under a partial-write name. Nothing else can tell the
host that. `bin/tgen_pw_probe` is the read-only check; `tgen_pw_probe()` is the
same gate in the driver, and every `--wstrb` path refuses rather than run.

### 4.14.2 Rules the RTL enforces

1. **The strobe is latched at `cfg_load`, from a quasi-static per-port bus** —
   exactly like `TGEN_WALK_BASE`/`BASIS`, and for the same reason: `tgen_cmd_t`
   is 348 bit and the command FIFO is 384, so 64 more bits do not fit in the
   packet. The host contract follows: **write the bank, then `CONFIG`/`LAUNCH`.**
   A bank write after `CONFIG` arms the NEXT task.
2. **The injected Write-Barrier stays full-line.** `axi_wstrb = in_fence ?
   all-ones : cfg_wstrb`. A barrier is an extended op, not a data write.
3. **An empty strobe on a write task is refused at launch** with
   `TASK_REFUSED`, and no AW leaves the engine. A W beat that updates nothing
   would look like a working partial write with a suspiciously good number.
   A READ task is untouched by this rule — it has no W beat.
4. **Reset is all ones**, and the host maps its own `0` to all ones, so a
   zero-initialised `tgen_config_t` is bit-for-bit the pre-2026-09-10 engine.

### 4.14.3 Sticky-config hazard

`TGEN_PW_WSTRB` survives soft reset, task completion and process exit. A leaked
partial mask turns the NEXT process's full-line write into a partial one: the
task completes, the op count is right, and 56 of the 64 bytes still hold
whatever was there before. The driver writes the register on **every** launch
path from `tgen_config_t.wstrb` and restores all-ones on every exit path
(`tgen_pw_disarm()`, and `tgen_pressure_disarm()`'s fifth entry). If a tool is
killed mid-run, `bin/tgen_pw_probe` prints both banks' current value.

### 4.14.4 Verification status (2026-09-11)

- **Silicon: the loaded image has the bank on BOTH ports.** TIMESTAMP reads
  `0x0000_2026_0910_0400` and `TGEN_PW_ID` reads `0x0000_0000_0101_5057` on
  port 1 and port 0. This checkout's RTL tag is `0x2026_0910_0240`: the two
  differ, and no build record exists on the rig, so this checkout's simulation
  is not a proof of the loaded build's exact source.
- **Hardware byte correctness: 266 / 266 PASS**
  (`log/partial_write_paths/20260911_013521_remeasure/smoke/`): LS DRAM, RS
  DRAM and HDM (Host Bias) homes with no holder / an LS M / an RS M holder, both
  hints, all six masks, port 1 alone, port 0 alone and both ports, plus two
  ports carrying DIFFERENT masks (`lo8` / `alternating32`). Per port the check
  holds AW = W = B = 8, a `PBEATS` delta of 8 (partial) or 0 (`full64`), a
  witness equal to that port's own mask, an idle port silent, and every
  sentinel line untouched.
- **Witness semantics, observed on silicon**: after a `full64` task
  `TGEN_PW_WITNESS` reads all ones — it latches every non-barrier W beat, not
  only partial ones — while `PBEATS` counts only the non-full beats.
- **Verilator gate: PASS** — `sim/traffic_generator/run_verilator.sh`, M-family
  8/8 (rerun 2026-09-11 in the campaign's `preflight/`). The checks read the
  strobe off the **W handshake**, not the register:
  the legacy all-ones default, `lo8` on every beat, `lo32`/`lo63`/`hi8`/
  `alternating32` verbatim, two ports carrying two different masks out of one
  `START_BOTH`, the `cfg_load` latch point (a bank write between `CONFIG` and
  `START` reaches the *next* task), 4 masked user beats against 3 full-line
  barrier beats under `fence_writes`, the empty-mask refusal with zero W beats,
  a zero strobe leaving read tasks alone, and `PBEATS` counting per port.
- **History (2026-09-10):** the image then loaded was `64'h2026_0822_0529` and
  answered `TGEN_PW_ID` with 0 — the capability gate refused every partial run.
- **Host software** — driver, both actors, the sweeper and
  `tests/smoke/pw_bytes_test.c` (the only thing in the repo that reads all 64
  bytes back after a device write; since 2026-09-11 it drives port 1, port 0
  or both with per-port masks and proves an HDM PA before it sets
  `target_hdm`). Performance: see
  `opened_issues/partial_write_paths/README.md`.

---

## 5. End-to-end example: capture a traffic burst

```c
// 1. Reset and start CLST capture on all 4 channels with one global write
//    each, so they begin on the same edge and share a t=0 timer.
wr64(BAR + 0x0080, 3); // global RESET
wr64(BAR + 0x0080, 1); // global START

// 2. Kick off 16 write requests at 0x1000_0000, stride 64, pattern = LBA
tgen_run_write(/*addr*/   0x10000000,
               /*pat*/    0x00000000_00000000ull,
               /*dpat*/   0x00000000_00000040ull,
               /*times*/  16,
               /*stride*/ 64,
               /*hint4*/  0x0);

// 3. Drain all 4 CLST channels using the §3.4 read loop until every
//    channel's CLST_DBG_RB[17] (empty) stays high for a while.

// 4. Stop capture on all channels with one global write.
wr64(BAR + 0x0080, 2); // global STOP

// 5. Continue running the read loop until all 4 ring buffers are drained.
```

> **Logging in capture order.** Beats are drained channel-by-channel, so
> the order they come off the bus is *not* their global capture order. To
> reconstruct a single timeline, buffer the decoded beats and sort by
> `tdata_raw_hi[63:32]` (the shared timestamp), breaking ties by channel
> index. The host driver (`clst_monitor_host.c`) does exactly this before
> writing each per-beat log. Within one timer-wrap window (§3.0) the order
> is exact.

---

## 6. Troubleshooting

| Symptom                                         | Likely cause                                                                 |
|--------------------------------------------------|-------------------------------------------------------------------------------|
| Reads return all-zero from a valid offset        | Access width mismatch: used a 32-bit read at a 4-byte-offset address — byteenable=0xF0 masks bit[0]. Use 64-bit accesses for all traffic generator registers. |
| `TGEN_DEVICE_READY` stuck at 0                   | (a) Previous task not ACKed — write `1` to `TGEN_TASK_DONE_ACK` (`0x0298`); or (b) 32-bit access used for a 64-bit register — see note above |
| `TGEN_LAST_TASK_DONE` stays 0 forever            | Downstream AXI never returns responses — check CXL IP link state; read `TGEN_DBG_AXI_CHAN` (`0x02B8`) to see which channel is stalled |
| CLST `beat_valid` never becomes 1                | Channel was never started (`STATUS[2:0] == 0`), or the AXI-ST channel is idle. Write `START` (`CTRL=1`). |
| CLST `STATUS[2:0]` reads `2` (OVERFLOW)          | Host polling too slow — at least one beat was dropped. Drain, check `CLST_DBG_RB[31:24]`, then `RESET` (or `START` to keep counters). |
| Random beats missing after restarting capture    | Old beats were left in the ring buffer from the previous session — `RESET` before re-enabling, or rely on `beat_seq` to detect the gap. |
| `TGEN_DEVICE_READY` stuck at `0` after a failed task | FSM landed in `TASK_ERROR` or `TASK_DONE` and ACK was never sent — write `1` to `TGEN_SOFT_RESET` (`0x02C0`) to recover without rebooting |
| `TGEN_WALK_ID` reads 0, walker bank readback is all-zero | The loaded bitstream has no walker: `0x0400` decodes to `SLAVE_NONE`, writes are dropped and reads return 0. Check `TIMESTAMP` via `avmm_check_version`, rebuild/reflash (§4.13.2) |
| A plain stride task suddenly walks a scattered address set | A previous process left `TGEN_WALK_CTRL[0]` (`walk_en`) set — it is sticky config. Write `TGEN_WALK_CTRL = 0` on both banks (§4.13.6) |
| `TASK_REFUSED` on a walker launch | One of the §4.13.7 guard rows (or an inherited §4.12 pressure row). Nothing was issued; fix the config and relaunch — no reset needed |
| `TGEN_WALK_STATUS[23:0]` never reaches the expected count in `SHADOW_STEP` | The STEP pulse was dropped because the engine was not in `EXEC_REQ` (launch was blocking, or the task already finished) — steps are not queued. Check `TGEN_DBG_STATE` and use a non-blocking launch (§4.13.4) |
| `TGEN_WALK_ACC` matches the golden model but the run is obviously wrong | A full-family digest is degenerate: identically 0 for `m ≥ 8`. Re-check with `cnt` and a `2^m − 1` prefix, or `SHADOW_STEP` (§4.13.5) |

---

## 7. Unified event trace (HDM + TGEN trace frames)

Three device-side event streams share the single 48-bit `st_clk` timer (§3.0),
so the host can read them over the BAR and merge **one timestamp-ordered event
trace** per cell (offline). For one serial device op the merged trace reads as
the causal chain `TGEN issue → CLST state change(s) → HDM DRAM access → TGEN
complete`.

| Source | Frame | Records |
|--------|-------|---------|
| CLST monitor (ch0–3) | `0x0100`–`0x01FF` | coherence cache-line state changes (existing) |
| **HDM monitor** | `0x0300`–`0x03FF` | the DCOH's physical DRAM accesses on the HDM AXI bus |
| **TGEN trace** | `0x02C8`–`0x02E0` | the device op issue/complete with coherence intent |

All three are gated by the **global** `START`/`STOP`/`RESET` at `0x0080`, and
all capture in the `ip2hdm_clk` (= `st_clk` = `axi_clk`) domain, so timestamping
needs no CDC. On global `RESET`/`START` the timer zeroes and all three rings
clear, guaranteeing one shared timeline per run.

### 7.1 HDM monitor (`0x0300` – `0x03FF`)

Taps the `ip2hdm_aximm0` AXI bus (IP side, before `mc_top`'s EMIF-clock CDC),
recording selected accepted handshakes, stamped with the shared timer. No
per-frame CTRL — gated by the global `0x0080` block.

**Coverage audit, 2026-09-08, loaded tag `202608220529`:** this is a trace ring,
not a lossless transaction counter. A filtered cold walk over 32 even lines
produced 32 ARs; the separately flushed 32 odd lines produced none. The tap
therefore has a channel/address blind spot; stride 2 is not evidence of a
128 B media granule. In addition, `BEAT_DONE` is acted on while AVMM
`waitrequest` is still asserted. On the acceptance cycle the next FIFO item
can be popped while the latch is suppressed. An offline reproduction with
four queued ARs reads IDs 1 and 3 and discards IDs 2 and 4, without overflow.
AR/AW/R/B counts from this interface are lower bounds, and a missing AR after
an AW cannot prove absence of a read. See
the tap rerun and reproduction.

| Offset | Bits | Access | Name | Notes |
|--------|------|--------|------|-------|
| `0x0308` | 64 | RO | `HDM_STATUS`    | `[2:0]` constant 0, `[8]` `beat_valid`, `[63:32]` readout `seq` (not accepted-request count) |
| `0x0310` | 64 | RO | `HDM_DATA_LO`   | `hdm_evt_t` non-ts bits (below) |
| `0x0318` | 64 | RO | `HDM_DATA_HI`   | `{ts[47:0], 16'h0}` |
| `0x0328` | 64 | WO | `HDM_BEAT_DONE` | write `1` to pop the current beat |

Same per-beat handshake as a CLST channel (§3.4). `HDM_DATA_LO` packing
(`hdm_evt_t`): `[1:0]` phase (`0`=AR, `1`=R, `2`=AW, `3`=B), `[47:2]` `addr` =
`a{r,w}addr[51:6]` (HDM device-offset line addr), `[59:48]` `id`, `[61:60]`
`resp` (R/B), `[62]` `wpartial` (AW: `wstrb` not all-ones). The 48-bit timestamp
is at `HDM_DATA_HI[63:16]`. On a device-cache **miss** the HDM frame shows the
`AR`/`AW`; on a **hit** it is silent (the miss signal).

#### 7.1.1 Optional address-range filter

Mirrors the CLST `0x0080` filter. The window is in HDM **device-offset** line
space (`a{r,w}addr[51:6]`), **not** the CXL PA — supply a device-offset window
(discover it empirically). Default off → capture everything. `R`/`B` carry no
address, so they are gated by an id-match scoreboard against the windowed
`AR`/`AW`.

| Offset | Bits | Access | Name | Notes |
|--------|------|--------|------|-------|
| `0x0330` | 64 | RW | `HDM_FILT_CTRL`  | `[0]` `addr_en` |
| `0x0338` | 64 | RW | `HDM_FILT_START` | `[51:0]` 64 B-aligned device-offset byte addr |
| `0x0340` | 64 | RW | `HDM_FILT_LEN`   | `[31:0]` window length in cache lines |

### 7.2 TGEN trace frame (`0x02C8` – `0x02E0`)

The traffic generator self-reports two beats per device op — **issue** (AR/AW
accepted) and **complete** (R-last / B) — with coherence intent, stamped from
the shared timer. Same handshake as the HDM frame.

| Offset | Bits | Access | Name | Notes |
|--------|------|--------|------|-------|
| `0x02C8` | 64 | RO | `TGEN_TRACE_STATUS`    | `[2:0]` state, `[8]` `beat_valid`, `[63:32]` `seq` |
| `0x02D0` | 64 | RO | `TGEN_TRACE_DATA_LO`   | `tgen_evt_t` `V[63:0]` |
| `0x02D8` | 64 | RO | `TGEN_TRACE_DATA_HI`   | `{ts[47:0], 12'h0, V[67:64]}` |
| `0x02E0` | 64 | WO | `TGEN_TRACE_BEAT_DONE` | write `1` to pop |

`tgen_evt_t` 68-bit value `V` = `{DATA_HI[3:0], DATA_LO[63:0]}`: `[67]` kind
(`0`=issue, `1`=complete), `[66]` dir (`0`=read, `1`=write), `[65:62]`
`cache_hint` (`a{r,w}user[3:0]`), `[61]` `target_hdm`, `[60]` `d2h_bypass`,
`[59:48]` `op_id` (`current_id` on issue, response id on complete), `[47:2]`
`addr` = `a{r,w}addr[51:6]`, `[1:0]` `resp` (on complete). The 48-bit timestamp
is at `DATA_HI[63:16]`. Write-fence barrier ops are excluded from the trace — precisely the barriers `TGEN_MODE_FENCE_WRITES` injects (`in_fence` in `traffic_generator_engine.sv`); a barrier issued as its own task (`awuser[3:0]=0011` via `TGEN_CACHE_HINT`, as `tgen_run_write_fence_timed` does) is traced like any write, `cache_hint=0x3`, and its issue→complete is the barrier's own AW→B (27.5 ns idle, measured 2026-09-03).

### 7.3 Host merge

The host's single `clst_mon` poll thread drains all three frames into one
`trace_evt_t` buffer and dumps it sorted by `(ts, source, seq)`. See
`host_spec.md` §11 and `coh_runner --trace --unified-trace-log`.
