# Uncore Performance-Counter Inventory — 2026-09-06 完整版（两张表，57 行）

来源：`git show bd559c37:doc/writing/appendix/writing.tex`（2026-09-07 提交，09-09 的 commit cd6ecafa 换成了现在的单表 `tbl:obs`）。
调查记录：`doc/writing/appendix/log.md` §Uncore Performance-Counter Inventory。
同目录 `pmon_inventory_full.tex` 是原文，一字未改。两个文件都不是论文正文：`writing.tex` 里现在用的是压缩后的单表 `tbl:obs`。

标记：无标记 = 读数进了本文结果；＊ = 只当仪器（gate / localizer / negative control）；† = 本机无文档、行为验证后使用；‡ = 程序化并读了但无可用信号，这个 null 本身是结论。

## 正文（表前的说明段）

This appendix lists every uncore performance-monitoring counter used in this work, so that each measurement can be traced to the hardware event that produced it. Table 1 covers the CHA and the mesh stop attached to it; Table 2 covers the memory-side, cross-socket and CXL-port boxes. A counter appears only if it was programmed into a hardware counter and read back in a recorded run, so events that exist in our headers but were never run are excluded. Core-private counters are excluded as well, because they are per-core rather than uncore; we use `OFFCORE_REQUESTS`, `OFFCORE_REQUESTS_OUTSTANDING`, `MEM_LOAD_RETIRED`, `MEM_LOAD_L3_HIT_RETIRED`, `MEM_LOAD_L3_MISS_RETIRED`, `L1D_PEND_MISS`, `DTLB_LOAD_MISSES`, `EXE_ACTIVITY`, `MACHINE_CLEARS` and `CPU_CLK_UNHALTED` to bound the core's own contribution to a latency.

**Two access paths.** The CHA and its mesh stop are read through model-specific registers, one register block per slice, because they have no complete `perf` enumeration on this part. Every other box — the memory controllers, the mesh-to-memory units, the two cross-socket boxes and the two CXL-port boxes — is read with `perf_event_open`, one file descriptor per box, selecting the package through the descriptor's CPU argument. Each box has four general-purpose counters, so an experiment that needs more events than that runs several passes over the same workload rather than multiplexing one pass. Two counter placements are not free choices: `TOR_OCCUPANCY` and `RxC_OCCUPANCY` in the CHA, and the two flow-queue occupancy events in the M3UPI, are legal only in counter 0, and a pass that puts them elsewhere silently reads zero.

**The measurement window.** Counters are read as a difference across a frozen shutter: the box is frozen, the counters are reset and programmed, the shutter opens, the workload runs, the shutter closes, and the counters are read. CHA counter read-back on this processor returns unreliable bits above bit 47, so every difference is masked to 48 bits before it is used. Where a quantity must be attributed to the operation under test rather than to ambient traffic, the same window is run twice — once with the operation and once idle — and the idle counts are subtracted. Occupancy events are always divided by the matching insert event from the same window, never by a clock, so what is reported is the residency of one transaction rather than a queue-depth-times-time product.

**Encoding traps that a reader reusing these events should know.** The CHA's `TOR_INSERTS` and `TOR_OCCUPANCY` take a 26-bit extended unit mask whose hit/miss and local/remote fields are pairs of bits that cancel when both are set, so the value that counts *every* request has both members of each pair set rather than cleared. The per-queue rejection events come in two sets that answer different questions — set 0 lists credit shortages and set 1 lists structural conflicts — and set 1's lowest bit re-includes the whole of set 0, so the mask for ``was this rejection structural'' excludes that bit. On the `perf` side, the three enumerated M3UPI boxes and the three enumerated UPI boxes are each one physical box read three times, so summing the indices triples the count. Finally, two `perf` handles opened on one box put more events on it than it has counters and the kernel then time-multiplexes them; our reader scales such counts back by the enabled/running ratio and reports the worst ratio it saw, so a run that quotes a multiplexed count says so.

## 表 1 — CHA + CMS（`tab:app:pmon-cha`，MSR 路径）

| # | Counter (event code) | Unit masks used | What it lets us see |
|---|---|---|---|
| | ***CHA — the caching/home agent: one instance per LLC slice, read through model-specific registers*** | | |
| 1 | `CLOCKTICKS` (0x01) ＊ | — | The uncore clock in the same window, which turns occupancy counts into time. |
| 2 | `RxC_INSERTS` (0x13) | `IRQ`, `IRQ_REJ`, `IPQ`, `PRQ`, `PRQ_REJ`, `RRQ`, `WBQ` | Arrivals at each ingress queue, by sender: local cores, the CXL device, the remote socket, and snoops. |
| 3 | `RxC_OCCUPANCY` (0x11) | `IPQ`, `RRQ`, `WBQ`; `IRQ` †, `PRQ` † | How long a request waits at the CHA's door before it is admitted. |
| 4 | `RxC_{IRQ,PRQ,IPQ, ISMQ,RRQ,WBQ}{0,1}_ REJECT` (0x18–0x29) | set 0: eight credit reasons; set 1: `ANY0`, `HA`, `LLC_VICTIM`, `SF_VICTIM`, `VICTIM`, `LLC_OR_SF_WAY`, `ALLOW_SNP`, `PA_MATCH` | Why a request was refused admission, per queue: set 0 is a credit shortage and set 1 a structural conflict, and only `SF_VICTIM` and `LLC_OR_SF_WAY` implicate the snoop filter. |
| 5 | `RxC_{REQ_Q,ISMQ, OTHER}{0,1}_RETRY` (0x2A–0x2F) ‡ | the same set-0 and set-1 lists | Retries over the union of the request queues; they read zero here in windows where the per-queue rejection events counted heavily, so those replace them. |
| 6 | `LLC_LOOKUP` (0x34) | state `LLC_S/E/M/F`, `SF_S`, `SF_E`, `SF_H`; request class in the extended mask | Where a lookup found the line and in what state; the `SF_S`/`SF_E` split shows that the filter records a state for the device rather than a presence bit. |
| 7 | `TOR_INSERTS` (0x35) | queue `IA`, `IO`, `PRQ_NON_IOSF`, `IPQ`, `RRQ`, `WBQ`, `ALL`, `EVICT`; extended mask: LLC hit/miss, local/remote home, opcode | Every transaction that opens a transaction-table entry at a slice: our address-to-slice localizer and our per-opcode request census. |
| 8 | `TOR_OCCUPANCY` (0x36) | the same vocabulary as `TOR_INSERTS` | Accumulated time that requests are outstanding at the home; divided by the matching insert count it gives one request's residency. |
| 9 | `LLC_VICTIMS` (0x37) | `M`, `E`, `S`, `F` | Cache capacity evictions: the control that separates cache-capacity pressure from snoop-filter pressure, which otherwise look alike. |
| 10 | `SF_EVICTION` (0x3D) | `M`, `E`, `S` | Snoop-filter capacity evictions, split by the state of the entry that was thrown out. |
| 11 | `REQUESTS` (0x50) | `READS_LOCAL`, `READS_REMOTE`, `WRITES_LOCAL`, `WRITES_REMOTE`, `INVITOE_LOCAL`, `INVITOE_REMOTE` | Read and write requests the home accepted, by requester socket; it also gives each device write opcode a signature. |
| 12 | `SNOOPS_SENT` (0x51) | `ALL`, `LOCAL`, `REMOTE`, `BCST_LOCAL`, `BCST_REMOTE`, `DIRECT_LOCAL`, `DIRECT_REMOTE` | Snoops the home issued, split into broadcast and directed and by the requester's socket. |
| 13 | `SNOOP_RESP` (0x5C), `SNOOP_RESP_LOCAL` (0x5D) | `RSPI`, `RSPS`, `RSPIFWD`, `RSPSFWD`, `RSPWB`, `RSPFWDWB`, `RSPCNFLCT`, `RSPFWD` | What the snooped caches answered; the forwarding bins separate a cache-to-cache handoff from an invalidation followed by a fetch from memory. |
| 14 | `DIR_LOOKUP` (0x53) | `SNP`, `NO_SNP` | Reads of the in-memory directory, split by whether the directory forced a snoop. |
| 15 | `DIR_UPDATE` (0x54) | `HA`, `TOR` | Writes to the in-memory directory, split by the pipeline that issued them: the directory's write amplification made visible. |
| 16 | `OSB` (0x55) | `LOCAL_INVITOE`, `LOCAL_READ`, `REMOTE_READ`, `REMOTE_READINVITOE`, `RFO_HITS_SNP_BCAST`, `OFF_PWRHEURISTIC` | Requests for which the home broadcast a snoop instead of waiting for the directory; the event counts requests, never the snoops they generate. |
| 17 | `HITME_LOOKUP` (0x5E), `HITME_HIT` (0x5F) | lookup `READ`, `WRITE`; hit `EX_RDS`, `SHARED_NONOWNREQ`, `SHARED_OWNREQ`, `WBMTOE`, `WBMTOI_OR_S` | Accesses to the directory cache and the ones that hit; without the lookup count a zero hit count cannot be told from an absent lookup. |
| 18 | `HITME_MISS` (0x60), `HITME_UPDATE` (0x61) ‡ | miss `SHARED_RDINVOWN`, `NOTSHARED_RDINVOWN`, `READ_OR_INV`; update: five allocate/update conditions | Programmed across runs of guaranteed misses and allocations and zero throughout, so directory-cache capacity and replacement are not measurable here. |
| 19 | `READ_NO_CREDITS` (0x58), `WRITE_NO_CREDITS` (0x5A) | per memory controller, `MC0`–`MC5` | Cycles in which the CHA held no credit to send a read or write to a memory controller: the first link of a back-pressure chain. |
| 20 | `IMC_READS_COUNT` (0x59), `IMC_WRITES_COUNT` (0x5B) | reads `NORMAL`, `PRIORITY`; writes `FULL`, `PARTIAL` and their priority twins | Requests the CHA issued toward memory, counted at the CHA, not at the controller. |
| 21 | `DIRECT_GO` (0x6E), `DIRECT_GO_OPC` (0x6D) | `HA_TOR_DEALLOC`, `HA_SUPPRESS_NO_D2C`; `EXTCMP`, `PULL`, `GO`, `GO_PULL`, `FAST_GO`, `FAST_GO_PULL` | Which completion the home returned and whether it took the fast form, for a device request as against a core's. |
| 22 | `MISC2` (0x6A) ＊ | `RMW_LATE_SF_INSERT`, `RMW_SF_LATE_CV` | Snoop-filter slow paths inside the home pipeline: the control that must stay quiet before a cost is attributed to queueing. |
| 23 | `PMM_QOS` (0x66) ＊ | `REJ_IRQ`, `THROTTLE_IRQ` | Persistent-memory throttling, which this machine has no hardware for; carried as a control that must read zero. |
| | ***CMS — the mesh stop in front of each CHA, in the same register space*** | | |
| 24 | `RxR_{OCCUPANCY,INSERTS, BYPASS,CRD_STARVED, BUSY_STARVED}` (0xE0–0xE5) | `AD`, `BL`, `AK`, `IV` message classes | Arrivals, waiting time, bypasses and starvation where mesh traffic enters the stop, before it reaches the slice. |
| 25 | `TxR_HORZ_{OCCUPANCY, INSERTS,CYCLES_FULL, STARVED}` (0xA0–0xA5), `TxR_VERT_{…}0` (0x90–0x9A) | `AD_ALL`, `BL_ALL`, and per injection agent `AD_AG0`, `AD_AG1` | Egress onto the horizontal and vertical mesh rings; which of the two pairs sees a line tells us whether probe and home share a mesh column. |
| 26 | `RING_BOUNCES_{HORZ,VERT}` (0xAC, 0xAA), `RING_SINK_ STARVED_{HORZ,VERT}` (0xAD, 0xAB), `RING_SRC_ THRTL` (0xAE), `DISTRESS_ ASSERTED` (0xAF) | `AD`, `BL`; vertical, horizontal | Deflections, starved sinks, and the mesh's own congestion throttle, which suppresses injection at the source rather than queueing it. |
| 27 | `{VERT,HORZ}_RING_{AK,IV}_ IN_USE` (0xB1, 0xB3, 0xB7, 0xB9) | all four directions | Ring utilisation on the response and invalidation classes. |
| 28 | `AG0_AD_CRD_{ACQUIRED0, OCCUPANCY0}` (0x80, 0x82), `STALL0_NO_TxR_HORZ_ CRD_{AD,BL}_AG0` (0xD0, 0xD4), `CMS_CLOCKTICKS` (0xC0) ＊ | all eight transgress targets | Credits for crossing between mesh regions, the cycles a stop stalled for want of one, and the stop's own clock. |

行数：28

Caption: Uncore counters used in the CHA and its mesh stop, both read through model-specific registers, four counters at a time, per slice. Every counter listed was programmed and read in at least one recorded run; events our headers define but no run ever programmed are omitted. Marks: unmarked, a reading appears in our results; ＊, instrument only (validity gate, address-to-slice localizer, or negative control), so no reading is quoted as a result; †, the event or its unit mask is undocumented for this box on our processor and we validated it behaviourally before use; ‡, programmed and read but returning no usable signal on this part, which is itself reported.

## 表 2 — M2M / iMC / UPI / M3UPI / CXL port（`tab:app:pmon-mem`，perf 路径）

| # | Counter (event code) | Unit masks used | What it lets us see |
|---|---|---|---|
| | ***M2M — mesh-to-memory, between the home agent and a memory controller*** | | |
| 1 | `DIRECTORY_LOOKUP` (0x20), `DIRECTORY_UPDATE` (0x21) | lookup `ANY`, `STATE_I`, `STATE_S`, `STATE_A`; update: the seven transition bits, hit/miss in the extended mask | The memory-side view of the in-memory directory, independent of the home agent's own directory events. |
| 2 | `IMC_READS` (0x24), `IMC_WRITES` (0x25) | `ALL`, `TO_DDR_AS_MEM` | Requests the M2M passed on to the controller: the middle term between what the home issued and what memory performed. |
| 3 | `TRACKER_INSERTS` (0x32), `TRACKER_OCCUPANCY` (0x33) | `CH0`, `CH1` | Read-tracker arrivals and residency, which is how long a request lives in the M2M after the home has closed its entry. |
| 4 | `WR_TRACKER_POSTED_ {OCCUPANCY,INSERTS}` (0x47, 0x48), `WR_TRACKER_ NONPOSTED_{…}` (0x4C, 0x4D) | `CH0`, `CH1` | Whether a write is posted at the M2M, and so whether the M2M still owes the home a completion. |
| 5 | `WPQ_NO_REG_CRD` (0x37) | `CHN0`, `CHN1` | Cycles with no write-queue credit toward the controller: the second link of the write back-pressure chain. |
| 6 | `RxC_AD_INSERTS` (0x02), `RxC_AD_OCCUPANCY` (0x03) | — | The M2M's own ingress from the mesh, so a wait can be placed before the M2M rather than inside it. |
| 7 | `DIRECT2CORE_TAKEN` (0x16) †, `DIRECT2CORE_ NOT_TAKEN_DIRSTATE` (0x17) | `EGRESS`, `NON_CISGRESS` | Whether the home returned data straight to the requesting core, and whether directory state is what refused it. |
| 8 | `DIRECT2UPI_NOT_TAKEN_ {DIRSTATE,CREDITS}` (0x1A, 0x1B), `DIRECT2UPI_ TXN_OVERRIDE` (0x1C) | — | The cross-socket twin, separating a directory-state refusal from a credit shortage. |
| 9 | `BYPASS_M2M_EGRESS` (0x15) | taken, not taken | Whether a return skipped the M2M's egress queue. |
| 10 | `PREFCAM_INSERTS` (0x56), `PREFCAM_DEMAND_DROPS` (0x58) ＊ | `XPT`, `UPI`, both channels | Speculative memory reads entering and leaving the prefetch buffer: the control that rules out a speculation difference. |
| | ***iMC — the memory controllers, read with `perf`, one descriptor per channel*** | | |
| 11 | `CAS_COUNT` (0x05) | `RD`, `WR`, `RD_UNDERFILL`, both pseudo-channels | Column accesses at the controller: our ground truth for whether memory moved, and the axis for delivered bandwidth. |
| 12 | `RPQ_INSERTS` (0x10), `RPQ_OCCUPANCY_PCH{0,1}` (0x80, 0x81), `RPQ_CYCLES_NE` (0x11) | inserts and busy cycles take both pseudo-channels in one mask; occupancy takes none | Read-queue arrivals, residency and busy time, splitting a loaded read latency into time inside the controller and time before it. |
| 13 | `WPQ_INSERTS` (0x20), `WPQ_OCCUPANCY_PCH{0,1}` (0x82, 0x83), `WPQ_CYCLES_NE` (0x21), `WPQ_CYCLES_FULL_ PCH{0,1}` (0x22, 0x16) | as above | The write twin, including the queue-full signal; its residency places a store fence's completion upstream of this queue. |
| 14 | `ACT_COUNT` (0x02), `PRE_COUNT` (0x03) ＊ | `RD` | Row activations and precharges: the control for whether a latency difference is row-buffer work rather than coherence work. |
| 15 | free-running `DCLK` ＊ | — | The controller's own clock, which turns queue occupancy into time without spending one of the four programmable counters. |
| | ***UPI and M3UPI — the cross-socket link and the mesh interface in front of it*** | | |
| 16 | `TxL_FLITS` (0x02), `RxL_FLITS` (0x03) | `ALL_DATA`, `NON_DATA`, `ALL_NULL`, per slot | Flits in each direction, separating payload from protocol: how many times a line's data actually crosses between sockets. |
| 17 | `TxL_INSERTS` (0x40), `TxL_OCCUPANCY` (0x42), `RxL_INSERTS` (0x30), `RxL_OCCUPANCY` (0x32) | receive side per slot; transmit side has no unit mask | Link-layer buffer arrivals and residency at both ends, which excludes the link's own queues as the site of a delay. |
| 18 | `DIRECT_ATTEMPTS` (0x12) | `D2C`, `D2K` ‡ | Attempts at a direct return, telling ``asked and refused'' from an instrument fault; the `D2K` half reads zero throughout. |
| 19 | `CLOCKTICKS` (0x01), `RxL0P_POWER_CYCLES` (0x25), `TxL0P_POWER_CYCLES` (0x27) ＊ | — | The link clock, and time in the half-width power state: a narrowed link is not delivering full width. |
| 20 | `RxC_INSERTS_VN0` (0x41), `RxC_OCCUPANCY_VN0` (0x45) | `AD_REQ`, `AD_SNP`, `AD_RSP`, `BL_RSP`, `BL_WB`, `BL_NCB`, `BL_NCS` | Which protocol class crossed the link, and how long it waited on the mesh side. |
| 21 | `TxC_AD_FLQ_{OCCUPANCY, INSERTS}` (0x1C, 0x2D), `TxC_BL_FLQ_{…}` (0x1D, 0x2E) | `VN0_REQ`, `VN0_RSP`; the data-class bits are taken by bit position | The last mesh-side queue before a request becomes flits; we take the data-class bits by position, as the tables name them inconsistently. |
| 22 | `D2C_SENT` (0x2B) | — | Direct-to-core returns actually sent: the counter that exposes an asymmetry between a host read and a device read of the same line. |
| 23 | `D2U_SENT` (0x2A) ‡ | — | The cross-socket twin; it reads zero in every window, including windows that must have exercised it, so its question stays open. |
| 24 | `TxR_HORZ_{OCCUPANCY, INSERTS,CYCLES_FULL}` (0xA0–0xA2) | `AD_ALL`, `BL_ALL` | The M3UPI's own mesh stop, covering the stretch between the link and the home slice. |
| | ***CXL port — the host-side cache-manager (CM) and data-path (DP) boxes of the CXL link*** | | |
| 25 | CM `TxC_PACK_BUF_INSERTS` (0x02) | `CACHE_REQ0`, `CACHE_REQ1` | Host-to-device cache requests leaving the port, i.e. the snoops aimed at the device; the channel carries no ambient host traffic. |
| 26 | CM `RxC_PACK_BUF_INSERTS` (0x41), `RxC_PACK_BUF_NE` (0x42), `RxC_PACK_BUF_FULL` (0x52) | `CACHE_REQ`, `CACHE_RSP`, `CACHE_DATA`, `MEM_REQ`, `MEM_DATA` | Device-to-host arrivals, and how full the port's buffer became: what excludes the host port as the place requests queue. |
| 27 | CM `TxC_FLITS` (0x05), `RxC_FLITS` (0x4B) | `VALID`, `PROT`, `CTRL`, `NO_HDR` | Flits in each direction on the CXL link, whose utilisation decides whether a device ceiling is set by the link or the interface. |
| 28 | CM `CLOCKTICKS` (0x01) ＊ | — | The port clock, and the gate confirming that the box counted at all. |
| 29 | DP `TxC_AGF_INSERTS` (0x02) | `U2C_REQ` | The same host-to-device snoops seen at the data-path box: a second witness, on different hardware. |

行数：29

Caption: Uncore counters used in the memory-side, cross-socket and CXL-port boxes, all read with `perf_event_open`, one descriptor per box, with the package selected through the descriptor's CPU argument. The three enumerated M3UPI boxes and the three enumerated UPI boxes are one physical box each read three times, so we read one index rather than summing them. Marks are as in Table 1.

