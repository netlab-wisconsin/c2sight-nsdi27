#ifndef __PLAT_MSR_H__
#define __PLAT_MSR_H__

#include <stdint.h>
int open_msr_fd(int* fd, uint32_t cpu);
int write_msr(int fd, uint32_t msr_addr, uint64_t value);
uint64_t read_msr(int fd, uint32_t msr_addr);
// global ctl address is at PMON_GBL_CTL_FRZ_ALL_ADDR. 
// mask is PMON_GBL_CTL_FRZ_ALL_MASK and shift is PMON_GBL_CTL_FRZ_ALL_SHIFT
void pmon_freeze_all(int fd, int freeze); // freeze=1 to freeze, freeze=0 to unfreeze
void pmon_reset_counters(int fd, uint32_t msr_addr); // mask is PMON_UNIT_CTL_RST_CTRS_MASK and shift is PMON_UNIT_CTL_RST_CTRS_SHIFT 
void pmon_reset_controls(int fd, uint32_t msr_addr); // mask is PMON_UNIT_CTL_RST_CTL_MASK and shift is PMON_UNIT_CTL_RST_CTL_SHIFT

// =========== Global Control and Status Registers ===========
#define PMON_GBL_CTL_FRZ_ALL_ADDR 0x2ff0
#define PMON_GBL_CTL_FRZ_ALL_MASK   0x0000000000000001
#define PMON_GBL_CTL_FRZ_ALL_SHIFT  0

// =========== PMON Unit Control and Status Registers ===========
// PMON Unit Control Register Fields
// --- Field: Freeze (FRZ) ---
// Bit 0: 1 = Freeze counters in this unit; 0 = Unfreeze (Enable).
#define PMON_UNIT_CTL_FRZ_MASK       0x0000000000000001
#define PMON_UNIT_CTL_FRZ_SHIFT      0
// --- Field: Reset Control (RST_CONTROL) ---
// Bit 8: 1 = Reset the Unit Control register itself.
#define PMON_UNIT_CTL_RST_CTL_MASK   0x0000000000000100
#define PMON_UNIT_CTL_RST_CTL_SHIFT  8
// --- Field: Reset Counters (RST_COUNTERS) ---
// Bit 9: 1 = Reset all counters in this unit.
#define PMON_UNIT_CTL_RST_CTRS_MASK  0x0000000000000200
#define PMON_UNIT_CTL_RST_CTRS_SHIFT 9

// PMON Counter Control Register Fields (*_PMON_CTLx)
// See Table 1-5: Baseline *_PMON_CTLx Register Field Definitions
// --- Field: Event Select (EVENT_SELECT) ---
// Bits 7:0: Select event to be counted.
#define PMON_CTL_EV_SEL_MASK        0x00000000000000FF
#define PMON_CTL_EV_SEL_SHIFT       0
// --- Field: Unit Mask (UMASK) ---
// Bits 15:8: Select subevents to be counted within the selected event.
#define PMON_CTL_UMASK_MASK         0x000000000000FF00
#define PMON_CTL_UMASK_SHIFT        8
// --- Field: Reset (RST) ---
// Bit 17: 1 = Clear the corresponding counter to 0.
#define PMON_CTL_RST_MASK           0x0000000000020000
#define PMON_CTL_RST_SHIFT          17
// --- Field: Edge Detect (EDGE_DET) ---
// Bit 18: 1 = Increment on rising edge (0->1); 0 = Increment every cycle event is asserted.
#define PMON_CTL_EDGE_DET_MASK      0x0000000000040000
#define PMON_CTL_EDGE_DET_SHIFT     18
// --- Field: Freeze on Overflow (FRZ_OVF) ---
// Bit 20: 1 = Freeze all counters in this domain when this counter overflows.
#define PMON_CTL_FRZ_OVF_MASK       0x0000000000100000
#define PMON_CTL_FRZ_OVF_SHIFT      20
// --- Field: Invert (INVERT) ---
// Bit 23: Invert comparison against Threshold.
// 0 = (Increment >= Threshold); 1 = (Increment < Threshold).
#define PMON_CTL_INVERT_MASK        0x0000000000800000
#define PMON_CTL_INVERT_SHIFT       23
// --- Field: Threshold (THRESH) ---
// Bits 31:24: Value to compare against the counter's incoming increment value.
#define PMON_CTL_THRESH_MASK        0x00000000FF000000
#define PMON_CTL_THRESH_SHIFT       24

#define NUM_CHA 60
#define CHA_PMON_MSR_ADDR_BASE 0x2000
#define CHA_PMON_MSR_STRIDE 0x10 
// CHA offset
#define CHA_UNIT_CTRL_OFFSET 0x0
#define CHA_UNIT_STATUS_OFFSET 0x1
#define CHA_CTRL_OFFSET 0x2
#define CHA_CTR_OFFSET 0x8

// =============================================================
// CHA PMON Counter Control: TOR_INSERT / TOR_OCCUPANCY Specifics
// =============================================================

// --- Field: TID Filter Enable (tid_en) ---
// Bit 16: 1 = Enable TID (Thread ID) filtering.
#define TOR_INSERT_PMON_CTL_TID_EN_MASK             0x0000000000010000ULL
#define TOR_INSERT_PMON_CTL_TID_EN_SHIFT            16

// =============================================================
// Extended Umask Fields (Bits 63:32)
// See Figure 2-2 and Table for UmaskExt Filter Details
// =============================================================

// --- Field: LLC Hit (HIT) ---
// Bit 32: Matches entries that Hit the LLC.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_HIT_MASK      0x0000000100000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_HIT_SHIFT     32
 
// --- Field: LLC Miss (MISS) ---
// Bit 33: Matches entries that Missed the LLC.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_MISS_MASK     0x0000000200000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_MISS_SHIFT    33

// --- Field: Remote Node Target (DDR) ---
// Bit 34: Match on Remote Node Target (labeled 'ddr' in table).
#define TOR_INSERT_PMON_CTL_EXT_UMASK_DDR_MASK      0x0000000400000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_DDR_SHIFT     34

// --- Field: PMM Target (PMM) ---
// Bit 35: Filter on requests to memory mapped to PMM.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_PMM_MASK      0x0000000800000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_PMM_SHIFT     35

// --- Field: HBM Target (HBM) ---
// Bit 36: Filter on requests to memory mapped to HBM.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_HBM_MASK      0x0000001000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_HBM_SHIFT     36

// --- Field: MMCFG Target (MMCFG) ---
// Bit 37: Filter on requests to memory mapped to MMCFG space.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_MMCFG_MASK    0x0000002000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_MMCFG_SHIFT   37

// --- Field: MMIO Target (MMIO) ---
// Bit 38: Filter on requests to memory mapped to MMIO space.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_MMIO_MASK     0x0000004000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_MMIO_SHIFT    38

// --- Field: Remote Node Target (REM) ---
// Bit 39: Just match on Remote Node Target.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_REM_MASK      0x0000008000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_REM_SHIFT     39

// --- Field: Local Node Target (LOC) ---
// Bit 40: Just Match on Local Node Target.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_LOC_MASK      0x0000010000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_LOC_SHIFT     40

// --- Field: Filter by Opcodes (MATCH_OPC) ---
// Bit 41: Enable filtering by Opcode (uses OPC field below).
#define TOR_INSERT_PMON_CTL_EXT_UMASK_MATCH_OPC_MASK  0x0000020000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_MATCH_OPC_SHIFT 41

// --- Field: Filter by PreMorphed Opcodes (PREMORPH_OPC) ---
// Bit 42: Filter by PreMorphed Opcodes.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_PREMORPH_OPC_MASK 0x0000040000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_PREMORPH_OPC_SHIFT 42

// --- Field: Opcode Match (OPC) ---
// Bits 53:43: 11-bit IDI Opcode to match (requires MATCH_OPC=1).
#define TOR_INSERT_PMON_CTL_EXT_UMASK_OPC_MASK      0x003FF80000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_OPC_SHIFT     43

// --- Field: Near Memory Cacheable (NM) ---
// Bit 54: Just match on Near Memory Cacheable Accesses.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_NM_MASK       0x0040000000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_NM_SHIFT      54

// --- Field: Non Near Memory Cacheable (NOT_NM) ---
// Bit 55: Just Match on Non Near Memory Cacheable Accesses.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_NOT_NM_MASK   0x0080000000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_NOT_NM_SHIFT  55

// --- Field: Non-Coherent Requests (NC) ---
// Bit 56: Match on Non-Coherent Requests.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_NC_MASK       0x0100000000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_NC_SHIFT      56

// --- Field: ISOC Requests (ISOC) ---
// Bit 57: Match on ISOC Requests.
#define TOR_INSERT_PMON_CTL_EXT_UMASK_ISOC_MASK     0x0200000000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_ISOC_SHIFT    57

// --- Field: L3 Hit RSD (L3HIT_RSD) ---
// Bit 58: (Description not provided in table, defined by bit position).
#define TOR_INSERT_PMON_CTL_EXT_UMASK_L3HIT_RSD_MASK 0x0400000000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_L3HIT_RSD_SHIFT 58

// --- Field: No Address (NO_ADDR) ---
// Bit 59: (Description not provided in table, defined by bit position).
#define TOR_INSERT_PMON_CTL_EXT_UMASK_NO_ADDR_MASK  0x0800000000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_NO_ADDR_SHIFT 59

// --- Field: IA Memory Access (IA_MEM_ACC) ---
// Bit 60: (Description not provided in table, defined by bit position).
#define TOR_INSERT_PMON_CTL_EXT_UMASK_IA_MEM_ACC_MASK 0x1000000000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_IA_MEM_ACC_SHIFT 60

// --- Field: Crab Abort (CRABABORT) ---
// Bit 62: (Description not provided in table, defined by bit position).
#define TOR_INSERT_PMON_CTL_EXT_UMASK_CRABABORT_MASK 0x4000000000000000ULL
#define TOR_INSERT_PMON_CTL_EXT_UMASK_CRABABORT_SHIFT 62

// =============================================================
// TOR_INSERTS / TOR_OCCUPANCY canonical sub-event encodings
// (ref #639667 Tables 2-124/2-125). umask[15:8] selects the source queue;
// "xtra" is the extended-umask value [57:32] — program it as
//   ctl |= (uint64_t)TOR_XTRA_* << TOR_XTRA_SHIFT.
//
// LANDMINE — loc/rem polarity: the canonical values INVERT the field names
// of Table 2-73. IA_MISS_DRD_LOCAL (0xC816FE) CLEARS bit40 ("loc") and
// keeps bit39 ("rem"); LOC_ALL (0xC000FF) does the same. Use these values
// verbatim; never compose locality from TOR_INSERT_PMON_CTL_EXT_UMASK_
// {LOC,REM}_MASK above.
// =============================================================
#define TOR_UMASK_IA          0x01   // IRQ: requests from iA cores
#define TOR_UMASK_IO          0x04   // PRQ: requests from IIO (IOSF)
#define TOR_UMASK_PRQ_NON_IOSF 0x20  // PRQ - Non IOSF (uncore guide Table 2-124/2-125):
                                     // the CXL.cache D2H path, for BOTH TOR_INSERTS
                                     // and TOR_OCCUPANCY (Table 2-125 sheet 7; measured
                                     // alive 2026-08-21, ds admission-split s12: 58-165
                                     // ns per device request, flat under load).
                                     // WITHDRAWN 2026-08-21: the 2026-08-14 note that
                                     // "TOR_OCCUPANCY.IO counts device traffic" came
                                     // from two occupancy events aliased onto ctr0 in
                                     // one group (bw_pmon.c BW_PMON_TORQ); IO (0x04,
                                     // PRQ-IOSF) counts PCIe only, as the manual says.
#define TOR_UMASK_IPQ         0x08   // remote-socket snoops
#define TOR_UMASK_RRQ         0x40   // remote-socket reads (UPI -> home CHA)
#define TOR_UMASK_WBQ         0x80   // remote-socket write-backs
#define TOR_UMASK_ALL         0xFF

#define TOR_XTRA_SHIFT        32
#define TOR_XTRA_IA                 0xC001FFULL  // all iA (cha_hash_probe-validated)
#define TOR_XTRA_IA_DRD             0xC817FFULL  // demand data reads (DRd, IDI 0x102)
#define TOR_XTRA_IA_HIT_DRD         0xC817FDULL  // DRd that hit the LLC
#define TOR_XTRA_IA_MISS_DRD        0xC817FEULL  // DRd that missed the LLC
#define TOR_XTRA_IA_MISS_DRD_LOCAL  0xC816FEULL  // ... HOMed locally
#define TOR_XTRA_IA_MISS_DRD_REMOTE 0xC8177EULL  // ... HOMed remotely
#define TOR_XTRA_IA_CLFLUSH         0xC8C7FFULL  // CLFlush (IDI 0x118)

// Composed filters (same recipe the canonical values use: no-filter
// baseline 0xC001FF + match_opc(b9) + premorph_opc(b10) + opcode at
// xtra[21:11]). Sanity: 0xC001FF | TOR_XTRA_OPC(0x102) == TOR_XTRA_IA_DRD.
// UPI-side IDI read opcodes (Table 3-4): RdData 0x502, RdDataMig 0x503.
#define TOR_XTRA_NOFILT       0xC001FFULL
#define TOR_XTRA_OPC(opc)     (0x600ULL | ((unsigned long long)(opc) << 11))
#define TOR_XTRA_RRQ_RDDATA    (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x502))
#define TOR_XTRA_RRQ_RDDATAMIG (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x503))
// RFO (IDI 0x100, Table 3-1 p345) -- the write-side class of the pressure
// pools and of a pair holder's re-write. Composed exactly like the DRd trio
// above: 0xC001FF | OPC(0x100) = 0xC807FF, and hit/miss clear bit 33 / bit 32.
#define TOR_XTRA_IA_RFO       (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x100))
#define TOR_XTRA_IA_HIT_RFO   (TOR_XTRA_IA_RFO & ~0x02ULL)
#define TOR_XTRA_IA_MISS_RFO  (TOR_XTRA_IA_RFO & ~0x01ULL)

// --- CXL memory-access filter (xtra bit 28 = ctl bit 60) -------------------
// Table 2-73 (p81) names ctl bit 60 `ia_mem_acc` and gives it NO description;
// Tables 2-124/2-125 list a TOR_INSERTS / TOR_OCCUPANCY sub-event named
// CXL_MEM_ACC whose bit pattern sets that bit and nothing else. Two names,
// one bit, and no documented semantics in either place.
//
// The bit position is anchored, not guessed. In those same tables hit=b32,
// miss=b33, ddr=b34, hbm=b36 and match_opc=b41 — and match_opc=b41 is xtra
// bit 9, which is exactly what the composition recipe above already relies
// on. The CXL_MEM_ACC pattern lands on xtra bit 28 under that same counting.
//
// USE IT AS A QUESTION, NOT AS A FACT. Whether it means "this entry's target
// is CXL-attached memory" is UNVERIFIED here. The discriminator is one A/B on
// this rig: the same filtered pair against device HDM (all CXL.mem) and
// against host DRAM (none). If the DRAM row reads ~0 while the HDM row tracks
// its unfiltered twin, the bit is the target filter. Anything else and the
// filtered columns get dropped, not reinterpreted.
#define TOR_XTRA_CXL_MEM_ACC_BIT 28
#define TOR_XTRA_CXL_MEM_ACC  (TOR_XTRA_NOFILT | (1ULL << TOR_XTRA_CXL_MEM_ACC_BIT))

// Write-side opcodes (the write-twin of IA_DRD, for CHA->memory write
// residency = "CHA issues DRAM write -> completion", the write analog of
// the read's ~65 ns). IA (IRQ) side, Table 3-1: WCiLF = full-line
// streaming store -> NonSnpWr to memory (the cleanest local memory write);
// WbMtoI/ItoM = dirty-evict / alloc full-line write. WBQ side (um=0x80),
// Table 3-5: the memory-write-action queue (may only hold remote writes).
#define TOR_XTRA_IA_WCILF     (TOR_XTRA_IA | TOR_XTRA_OPC(0x10C))  // 0xC867FF streaming store full
#define TOR_XTRA_IA_ITOM      (TOR_XTRA_IA | TOR_XTRA_OPC(0x188))  // 0xC467FF alloc full-line write
#define TOR_XTRA_IA_WBMTOI    (TOR_XTRA_IA | TOR_XTRA_OPC(0x184))  // 0xC267FF dirty writeback evict
#define TOR_XTRA_WBQ_NONSNPWR (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x403))  // WBQ write-line-to-mem
#define TOR_XTRA_WBQ_WBMTOI   (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x400))  // WBQ M-writeback-to-mem

// UMASK for CHA Event: SNOOPS_SENT
// =============================================================
// CHA Event: SNOOPS_SENT (0x51) - Umask Extensions
// See Table: Extension for SNOOPS_SENT
// =============================================================

// --- Extension: ALL ---
// Bit 0 of Umask (Bit 8 of Register): All snoops.
#define SNOOPS_SENT_PMON_UMASK_ALL_MASK          0x01

// --- Extension: LOCAL ---
// Bit 2 of Umask (Bit 10 of Register): Snoops sent for Local Requests.
#define SNOOPS_SENT_PMON_UMASK_LOCAL_MASK        0x04

// --- Extension: REMOTE ---
// Bit 3 of Umask (Bit 11 of Register): Snoops sent for Remote Requests.
#define SNOOPS_SENT_PMON_UMASK_REMOTE_MASK       0x08

// --- Extension: BCST_LOCAL ---
// Bit 4 of Umask (Bit 12 of Register): Broadcast snoops for Local Requests.
#define SNOOPS_SENT_PMON_UMASK_BCST_LOCAL_MASK   0x10

// --- Extension: BCST_REMOTE ---
// Bit 5 of Umask (Bit 13 of Register): Broadcast snoops for Remote Requests.
#define SNOOPS_SENT_PMON_UMASK_BCST_REMOTE_MASK  0x20

// --- Extension: DIRECT_LOCAL ---
// Bit 6 of Umask (Bit 14 of Register): Directed snoops for Local Requests.
#define SNOOPS_SENT_PMON_UMASK_DIRECT_LOCAL_MASK 0x40

// --- Extension: DIRECT_REMOTE ---
// Bit 7 of Umask (Bit 15 of Register): Directed snoops for Remote Requests.
#define SNOOPS_SENT_PMON_UMASK_DIRECT_REMOTE_MASK 0x80


// UMASK for CHA Event: REQUESTS
// =============================================================
// CHA Event: REQUESTS (0x50) - "HA Read and Write Requests"
// Umask [15:8]. LOCAL/REMOTE here is the ORIGIN of the request that
// reaches the home agent (ref #639667 Table 2-99):
//   LOCAL  = a local-socket core request that missed the SF/LLC
//   REMOTE = a request arriving from the remote socket over UPI
// This is the input side of the home agent — the request-side mirror
// of SNOOPS_SENT (which uses the same LOCAL/REMOTE request-origin axis).
// "Reads" include all read opcodes (RFO included); a store that steals
// a line is an RFO and counts here as a READ.
// =============================================================
#define REQUESTS_PMON_UMASK_READS_LOCAL    0x01
#define REQUESTS_PMON_UMASK_READS_REMOTE   0x02
#define REQUESTS_PMON_UMASK_READS          0x03
#define REQUESTS_PMON_UMASK_WRITES_LOCAL   0x04
#define REQUESTS_PMON_UMASK_WRITES_REMOTE  0x08
#define REQUESTS_PMON_UMASK_WRITES         0x0C
#define REQUESTS_PMON_UMASK_INVITOE_LOCAL  0x10
#define REQUESTS_PMON_UMASK_INVITOE_REMOTE 0x20
#define REQUESTS_PMON_UMASK_INVITOE        0x30


// =============================================================
// CHA Events (Directly Measured CHA Box Events)
// See Table 2-76: Directly Measured CHA Box Events
// =============================================================

// --- Basic Clock/Flow Events ---
#define CHA_EV_CLOCKTICKS                  0x01 // Clock ticks of the uncore CHA
#define CHA_EV_RxC_OCCUPANCY               0x11 // Ingress (from CMS) Occupancy
#define CHA_EV_RxC_INSERTS                 0x13 // Ingress (from CMS) Allocations

// --- CMS Rejects/Retries (Sets 0 & 1) ---
#define CHA_EV_RxC_IRQ0_REJECT             0x18 // IRQ Requests (from CMS) Rejected - Set 0
#define CHA_EV_RxC_IRQ1_REJECT             0x19 // IRQ Requests (from CMS) Rejected - Set 1
#define CHA_EV_RxC_PRQ0_REJECT             0x20 // PRQ Requests (from CMS) Rejected - Set 0
#define CHA_EV_RxC_PRQ1_REJECT             0x21 // PRQ Requests (from CMS) Rejected - Set 1
#define CHA_EV_RxC_IPQ0_REJECT             0x22 // IPQ Requests (from CMS) Rejected - Set 0
#define CHA_EV_RxC_IPQ1_REJECT             0x23 // IPQ Requests (from CMS) Rejected - Set 1
#define CHA_EV_RxC_ISMQ0_REJECT            0x24 // ISMQ Rejects - Set 0
#define CHA_EV_RxC_ISMQ1_REJECT            0x25 // ISMQ Rejects - Set 1
#define CHA_EV_RxC_RRQ0_REJECT             0x26 // RRQ Rejects - Set 0
#define CHA_EV_RxC_RRQ1_REJECT             0x27 // RRQ Rejects - Set 1
#define CHA_EV_RxC_WBQ0_REJECT             0x28 // WBQ Rejects - Set 0
#define CHA_EV_RxC_WBQ1_REJECT             0x29 // WBQ Rejects - Set 1

#define CHA_EV_RxC_REQ_Q0_RETRY            0x2A // Request Queue Retries - Set 0
#define CHA_EV_RxC_REQ_Q1_RETRY            0x2B // Request Queue Retries - Set 1
#define CHA_EV_RxC_ISMQ0_RETRY             0x2C // ISMQ Retries - Set 0
#define CHA_EV_RxC_ISMQ1_RETRY             0x2D // ISMQ Retries - Set 1
#define CHA_EV_RxC_OTHER0_RETRY            0x2E // Other Retries - Set 0
#define CHA_EV_RxC_OTHER1_RETRY            0x2F // Other Retries - Set 1

// =============================================================
// UMASKS for the INGRESS and REJECT/RETRY events (ldir_sf_busy, ds
// doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §8).  Every value below was read
// off the SPR uncore PMON guide (ref #639667) page by page:
//   Table 2-100 p102  RxC_INSERTS         -> UM_RXC_INS_*
//   Table 2-109 p107  RxC_OCCUPANCY       -> UM_RXC_OCC_*   (counter 0 ONLY)
//   Table 2-104 p104  RxC_IRQ1_REJECT     -> UM_RXC_REJ1_*
//   Table 2-115 p110  RxC_REQ_Q1_RETRY    -> the SAME set-1 bit assignment
//   Table 2-117 p111  RxC_RRQ1_REJECT     -> the SAME set-1 bit assignment
//   Table 2-114 p110  RxC_REQ_Q0_RETRY    -> UM_RXC_RETRY0_*
//   Table 2-98  p101  READ_NO_CREDITS     -> UM_READ_NO_CREDITS_*
//
// THE TWO SETS ARE TWO DIFFERENT QUESTIONS, and mixing them is the trap this
// block exists to prevent.  SET 1 carries the STRUCTURAL reasons -- the
// request could not be admitted because a cache/SF structure said no.  SET 0
// carries the CREDIT reasons -- the request could not be admitted because
// there was no credit to emit something.  The ldir_sf_busy question ("is the
// snoop filter itself the bottleneck") is decided by which set lights up, so
// a reject counted under the wrong set inverts the conclusion.
//
// WHY set-1 has ONE name table for four events.  IRQ1 / PRQ1 / RRQ1 / WBQ1 /
// REQ_Q1 all publish the same eight bits in the same order (Tables 2-104,
// 2-113, 2-117, 2-119, 2-115) -- the event picks the QUEUE, the umask picks
// the REASON.  REQ_Q1 (0x2B) is the union queue: "REQUESTQ includes IRQ, PRQ,
// IPQ, RRQ, WBQ (everything except ISMQ)" (Table 2-115's own definition), so
// one REQ_Q1 group covers every row of the experiment.
// =============================================================

// --- RxC_INSERTS (0x13) sub-queues.  IRQ = this socket's cores, PRQ = the
// CXL/PCIe device, RRQ = the remote socket over UPI.  The *_REJ twins count
// insert attempts that BOUNCED, so rejects/inserts is a per-queue ratio.
#define UM_RXC_INS_IRQ           0x01
#define UM_RXC_INS_IRQ_REJ       0x02
#define UM_RXC_INS_IPQ           0x04
#define UM_RXC_INS_PRQ           0x10
#define UM_RXC_INS_PRQ_REJ       0x20
#define UM_RXC_INS_RRQ           0x40
#define UM_RXC_INS_WBQ           0x80

// --- RxC_OCCUPANCY (0x11), COUNTER 0 ONLY.  Table 2-109 lists THREE queues
// and stops: there is no IRQ and no PRQ occupancy on this part.  So "how long
// does a request wait at the CHA door" is answerable for the remote-socket
// path (RRQ) and NOT for the core path or the device path -- that asymmetry
// is a finding to report, never a gap to paper over with another queue.
#define UM_RXC_OCC_IPQ           0x04
#define UM_RXC_OCC_RRQ           0x40
#define UM_RXC_OCC_WBQ           0x80

// --- Set 1: the STRUCTURAL reject reasons (IRQ1 0x19 / PRQ1 0x21 /
// RRQ1 0x27 / WBQ1 0x29 / REQ_Q1 0x2B).
// SF_VICTIM and LLC_OR_SF_WAY are the two that would indict the snoop filter;
// PA_MATCH is an address conflict with an outstanding request, which is a
// same-set/same-line hazard rather than a capacity one.
#define UM_RXC_REJ1_ANY0         0x01  // any condition the SET-0 counter lists
#define UM_RXC_REJ1_HA           0x02
#define UM_RXC_REJ1_LLC_VICTIM   0x04
/* THE ENCODING IS CONFIRMED; THE MANUAL'S DESCRIPTION OF IT IS NOT.
 * Re-audited against the PDF 2026-08-24.  0x08 is right -- every set-1 table
 * (2-102, 2-104, 2-111, 2-113, 2-115, 2-117, 2-119) puts SF_VICTIM at
 * bxxxx1xxx.  But all seven print the description as
 *
 *     SF Victim / "Requests did not generate Snoop filter victim"
 *
 * i.e. a NEGATION, which would make this counter the rejects that did NOT
 * involve an SF victim -- the opposite of what every use of it here assumes.
 * The sibling rows argue it is an Intel typo: LLC_VICTIM is plainly "LLC
 * Victim", and LLC_OR_SF_WAY says "way conflict with another request THAT
 * CAUSED THE REJECT".  The positive form is never stated anywhere.
 *
 * ldir_sf_busy's headline ("99.9 % of the rejects carry the SF-victim
 * reason") rests on this row, so it needs a BEHAVIOURAL control, not a
 * reading of the prose: a cell with the SF pressure parked must drive this
 * counter to zero.  Until that control is run, treat the semantics as
 * unconfirmed and the encoding as confirmed. */
#define UM_RXC_REJ1_SF_VICTIM    0x08
#define UM_RXC_REJ1_VICTIM       0x10
#define UM_RXC_REJ1_LLC_OR_SF_WAY 0x20 // way conflict with another request
#define UM_RXC_REJ1_ALLOW_SNP    0x40
#define UM_RXC_REJ1_PA_MATCH     0x80  // address match with an outstanding req
/* 0xFF MIXES THE TWO SETS THIS BLOCK EXISTS TO KEEP APART (audit 2026-08-24).
 * Bit 0 of set 1 is ANY0 = "any condition listed in the IRQ0 Reject counter
 * was true", i.e. the whole set-0 CREDIT list.  A umask counts an event
 * matching ANY set bit, so 0xFF folds every credit reason into what reads as
 * the structural total.  Use UM_RXC_REJ1_STRUCT (0xFE) when the question is
 * "was it structural"; 0xFF is only "was there a reject at all", which is
 * what BW_PMON_SFB_INGRESS_RRQ's slot 2 wants.  (Set 0 has no mirror of this
 * problem: there is no ANY1 bit.) */
#define UM_RXC_REJ1_STRUCT       0xFE  // every STRUCTURAL reason, ANY0 excluded
#define UM_RXC_REJ1_ANY          0xFF  // every reason (the "was there a reject
                                       // at all" total; see the note below)
// SF-ATTRIBUTED only.  This is the mask a conclusion of the form "the reject
// was the snoop filter's fault" may use, and nothing wider.
#define UM_RXC_REJ1_SF_ANY       (UM_RXC_REJ1_SF_VICTIM | UM_RXC_REJ1_LLC_OR_SF_WAY)

// --- Set 0: the CREDIT / ring reject reasons (REQ_Q0_RETRY 0x2A; the same
// assignment on IRQ0 0x18 / PRQ0 0x20 / RRQ0 0x26 / WBQ0 0x28).
// IV_NON_UPI is the ONE credit wall the snoop filter can cause: a capacity
// victim's back-invalidation is an IV ring message, and a CHA that cannot
// inject one stalls the request that caused the victim.
#define UM_RXC_RETRY0_AD_REQ_VN0 0x01  // no AD VN0 credit to generate a request
#define UM_RXC_RETRY0_AD_RSP_VN0 0x02
#define UM_RXC_RETRY0_BL_RSP_VN0 0x04
#define UM_RXC_RETRY0_BL_WB_VN0  0x08
#define UM_RXC_RETRY0_BL_NCB_VN0 0x10
#define UM_RXC_RETRY0_BL_NCS_VN0 0x20
#define UM_RXC_RETRY0_AK_NON_UPI 0x40  // cannot inject an AK ring message
#define UM_RXC_RETRY0_IV_NON_UPI 0x80  // cannot inject an IV ring message
#define UM_RXC_RETRY0_ANY        0xFF

// --- READ_NO_CREDITS (0x58): no credit for the CHA to send a read into the
// iMC.  Six memory controllers on this part, bits 0-5 (Table 2-98); the ANY
// mask is 0x3F and NOT 0xFF -- bits 6-7 are not defined and a wider mask is
// an undefined-encoding read, not a more inclusive one.
#define UM_READ_NO_CREDITS_MC0   0x01
#define UM_READ_NO_CREDITS_ANY   0x3F

// --- SF_EVICTION (0x3D): the capacity victim itself, split by the state of
// the entry that was thrown out (Table 2-120).  ANY = M|E|S.
#define UM_SF_EVICTION_M         0x01
#define UM_SF_EVICTION_E         0x02
#define UM_SF_EVICTION_S         0x04
#define UM_SF_EVICTION_ANY       0x07

// --- DIR_LOOKUP (0x53) / DIR_UPDATE (0x54), Tables 2-81 / 2-82.
#define UM_DIR_LOOKUP_SNP        0x01  // directory not clean -> snoops sent
#define UM_DIR_LOOKUP_NO_SNP     0x02  // directory clean -> no snoop needed
#define UM_DIR_LOOKUP_ANY        0x03
#define UM_DIR_UPDATE_HA         0x01  // dir-update memory write from the HA pipe
#define UM_DIR_UPDATE_TOR        0x02  // ... from the TOR pipe (remote hit, C2C)
#define UM_DIR_UPDATE_ANY        0x03

// --- Cache & TOR Events ---
#define CHA_EV_LLC_LOOKUP                  0x34 // Cache Lookups
#define CHA_EV_TOR_INSERTS                 0x35 // TOR Inserts
#define CHA_EV_TOR_OCCUPANCY               0x36 // TOR Occupancy
#define CHA_EV_LLC_VICTIMS                 0x37 // Lines Victimized
#define CHA_EV_MISC                        0x39 // Cbo Misc
#define CHA_EV_SF_EVICTION                 0x3D // Snoop Filter Capacity Evictions

// --- Request/Snoop Traffic ---
#define CHA_EV_REQUESTS                    0x50 // HA Read and Write Requests
#define CHA_EV_SNOOPS_SENT                 0x51 // Snoops Sent
#define CHA_EV_DIR_LOOKUP                  0x53 // Multi-socket cacheline directory state lookups
#define CHA_EV_DIR_UPDATE                  0x54 // Multi-socket cacheline directory state updates
#define CHA_EV_OSB                         0x55 // OSB Snoop Broadcast
// Unit masks for OSB (Table 2-93, p98).  The event counts BY REQUEST -- "counts
// by 1 per request causing OSB snoops to be broadcast.  Does not count all the
// snoops generated by OSB" -- so a per-op ratio is per REQUEST, never per snoop.
// LOCAL / REMOTE here is the REQUEST's origin, the same axis SNOOPS_SENT uses.
#define UM_OSB_LOCAL_INVITOE        0x01  // local InvItoE (an RFO's ownership leg)
#define UM_OSB_LOCAL_READ           0x02  // local Rd
#define UM_OSB_REMOTE_READ          0x04  // remote Rd
#define UM_OSB_REMOTE_READINVITOE   0x08  // remote Rd InvItoE
#define UM_OSB_RFO_HITS_SNP_BCAST   0x10  // RFO hit S, snoop broadcast
#define UM_OSB_OFF_PWRHEURISTIC     0x20  // OSB off by the power heuristic
#define UM_OSB_LOCAL                0x03  // LOCAL_INVITOE | LOCAL_READ
#define UM_OSB_REMOTE               0x0C  // REMOTE_READ | REMOTE_READINVITOE
#define UM_OSB_BCST_ANY             0x1F  // the five broadcast-causing bits
#define CHA_EV_WB_PUSH_MTOI                0x56 // WbPushMtoI
#define CHA_EV_BYPASS_CHA_IMC              0x57 // CHA to iMC Bypass

// --- Credit/Flow Control ---
#define CHA_EV_READ_NO_CREDITS             0x58 // CHA iMC CHNx READ Credits Empty
#define CHA_EV_IMC_READS_COUNT             0x59 // HA to iMC Reads Issued
#define CHA_EV_WRITE_NO_CREDITS            0x5A // CHA iMC CHNx WRITE Credits Empty
#define CHA_EV_IMC_WRITES_COUNT            0x5B // CHA to iMC Full Line Writes Issued

// --- Responses & HitMe Cache ---
#define CHA_EV_SNOOP_RESP                  0x5C // Snoop Responses Received
#define CHA_EV_SNOOP_RESP_LOCAL            0x5D // Snoop Responses Received Local
#define CHA_EV_HITME_LOOKUP                0x5E // Counts Number of times HitMe Cache is accessed
#define UM_HITME_LOOKUP_READ               0x01 // remote socket read requests (SPR Table 2-84)
#define UM_HITME_LOOKUP_WRITE              0x02 // remote socket write (writeback) requests
#define UM_HITME_LOOKUP_ANY                0x03 // READ|WRITE = any HitMe access (SPR Table 2-84)
#define CHA_EV_HITME_HIT                   0x5F // Counts Number of Hits in HitMe Cache
#define UM_HITME_HIT_EX_RDS                0x01 // remote read hits entry in E state (Table 2-83)
#define UM_HITME_HIT_SHARED_NONOWNREQ      0x02 // remote non-ownership read hits S state
#define UM_HITME_HIT_SHARED_OWNREQ         0x04 // remote ownership read hits S state
#define UM_HITME_HIT_WBMTOE                0x08 // remote WbMtoE hits
#define UM_HITME_HIT_WBMTOI_OR_S           0x10 // remote writeback-to-I/S hits
#define UM_HITME_HIT_ANY                   0x1F
#define CHA_EV_HITME_MISS                  0x60 // Counts Number of Misses in HitMe Cache
#define UM_HITME_MISS_SHARED_RDINVOWN      0x20 // remote RdInvOwn to shared line, missed (Table 2-85)
#define UM_HITME_MISS_NOTSHARED_RDINVOWN   0x40 // remote RdInvOwn, not shared, missed
#define UM_HITME_MISS_READ_OR_INV          0x80 // remote RdCode/RdData/RdCur/RdInv/Inv*, missed
#define UM_HITME_MISS_ANY                  0xE0
#define CHA_EV_HITME_UPDATE                0x61 // Counts number of Allocate/Update to HitMe Cache
#define UM_HITME_UPD_DEALLOC_RSPFWDI_LOC   0x01 // RspIFwd* for a LOCAL req: converted HitMe SF entry (Table 2-86)
#define UM_HITME_UPD_RSPFWDI_REM           0x02 // RspIFwd* / local HitM-E fwd for a REMOTE req: alloc/update
#define UM_HITME_UPD_SHARED                0x04 // entry updated to SHARED
#define UM_HITME_UPD_RDINVOWN              0x08 // updated on remote RdInvOwn even without RspFwdI*
#define UM_HITME_UPD_DEALLOCATE            0x10 // deallocate HitMe reads without RspFwdI*
#define UM_HITME_UPD_ANY                   0x1F

// --- PMM Events ---
#define CHA_EV_PMM_MEMMODE_NM_SETCONFLICTS 0x64 // PMM Memory Mode related events
#define CHA_EV_PMM_MEMMODE_NM_INVITOX      0x65 // PMM Memory Mode related events
#define CHA_EV_PMM_QOS                     0x66
#define CHA_EV_PMM_QOS_OCCUPANCY           0x67

// --- Misc & Direct GO ---
#define CHA_EV_MISC2                       0x6A // Cbo Misc2
#define CHA_EV_DIRECT_GO_OPC               0x6D // Direct GO
#define CHA_EV_DIRECT_GO                   0x6E // Direct GO



// =============================================================
// v2.3 QUEUE CENSUS (ds doc/specs/2026-08-25-ldir-sf-busy-update-ds.zh.md §4)
//
// EVERY ENCODING BELOW WAS READ OFF THE SPR UNCORE PMON GUIDE (ref #639667)
// AND THE TABLE + PAGE IS IN THE COMMENT.  A wrong umask does not fail: the
// counter reads ZERO and the pass looks like a clean negative result.  That is
// why the page numbers live here and not in a commit message.
//
// FOUR OF THE ENCODINGS ARE **UNDOCUMENTED** and say so where they are
// defined.  Three of them (RxC_OCCUPANCY.IRQ / .PRQ and the RxC_EXT_STARVED
// event code) have never been read on this part and are gated behind the A/B
// of ds §4.7 -- until it passes, their read-back goes into the run manifest's
// `undoc_umask_ab` field and into no summary (ds §9 rule 2).  The fourth,
// TOR_OCCUPANCY.RRQ, is undocumented but has already been MEASURED alive here.
//
// VERIFICATION PASS, 2026-08-25: every value in this block was checked against
// the PDF page by page.  Five of the ds's claims were WRONG and are corrected
// here, each with a note: the 0xD0-0xD7 stall layout, the 0x80-0x8F credit
// layout, RxR_OCCUPANCY.BL_CRD, the ISMQ set-0/set-1 conflation, and the
// SNOOP_RESP RSPFWD omission.
// =============================================================

// --- CHA: the undocumented ingress-occupancy umasks (ds §4.7) --------------
// Table 2-109 (p106) defines RxC_OCCUPANCY for IPQ (0x04), RRQ (0x40) and WBQ
// (0x80) and STOPS -- no IRQ, no PRQ.  But three derived metrics in Table 2-77
// (p87) -- AVG_INGRESS_DEPTH, AVG_INGRESS_LATENCY and
// AVG_INGRESS_LATENCY_WHEN_NE -- all compute with RxC_OCCUPANCY.IRQ.  The
// guide therefore requires an encoding it never publishes.  The values below
// MIRROR THE RxC_INSERTS BIT POSITIONS for the same queues; that is an
// inference, not a documented value, and the failure mode is a silent zero.
//
// 0x01 (IRQ) IS UNDOCUMENTED BUT ALREADY MEASURED ALIVE ON THIS PART, and that
// halves ds §4.7's A/B before it runs.  BW_PMON_INGRESS has programmed it
// since the bw-lat decomposition; in log/host_hdm_bw_lat/decomp1_ingress the
// solo cell reads RxC_OCCUPANCY.IRQ 138,810,850 over RxC_INSERTS.IRQ
// 13,343,920 = 10.4 uncore cycles per insert (~4.5 ns at 2.3 GHz), which is
// exactly the "single digits to low teens, and greater than zero" that ds §4.7
// set as the pass condition.  That group's own published cross-check passes in
// the same row -- its IRQ inserts land within 1 % of TOR_INSERTS.IA -- so the
// denominator is real too.
// WHAT IS STILL OPEN is not "does it count" but WHAT WINDOW IT COVERS:
// specifically whether the wait AFTER a request is bounced off the queue is
// inside it (doc/writing/plots/path2_bw_lat_curve/caption.md keeps that as the
// unverified step in its "other" remainder).  Pass 11 therefore still runs,
// but a zero from it would be news about the cell, not about the umask.
// 0x10 (PRQ) WAS MEASURED ALIVE 2026-08-26 (qcensus plan Task 0, from census
// block B4's pass-11 cells, `sfb_intraC x alloc.dev:cleanevict`).  Three
// independent reasons, and they need all three because a stuck counter and a
// CLOCKTICKS alias both look like data:
//   - occ/ins is 13.3 cycles at rung 50 and 41.7 at rung 150 -- a queue depth,
//     inside the plausible 1..1000 window;
//   - it RISES with the rung, so it tracks the queue and not the clock;
//   - it reads EXACTLY 0 on every cell with no device traffic at CHA X (rung 0
//     and all `diff` cells), where a CLOCKTICKS alias would read ~4.6e9 and a
//     stuck counter would not move at all.
// So the PRQ occupancy is reported like any other counter from v2.5 on; only
// the WBQ and ALL umasks of TOR_OCCUPANCY are still unvalidated.
#define UM_RXC_OCC_IRQ_UNDOC     0x01  // undocumented; MEASURED alive, see above
#define UM_RXC_OCC_PRQ_UNDOC     0x10  // undocumented; MEASURED alive 2026-08-26

// DEAD, AND WORSE THAN DEAD -- MEASURED 2026-08-25.  Event code 0x12 with
// umask 0x01 returns THE UNCORE CLOCK.
//
// The hope: Table 2-77 (p87) defines CYC_INGRESS_BLOCKED, "Cycles the Ingress
// Request Queue arbiter was Blocked", in terms of an event it calls
// RxC_EXT_STARVED -- a direct counter for "time spent waiting for the CHA
// pipeline", which no documented SPR event gives.  That name appears EXACTLY
// ONCE in the whole CHA chapter, in that equation.  Table 2-76 (p85-87), the
// complete directly-measured CHA event list, jumps from 0x11 straight to 0x13,
// so 0x12 was the empty slot between its neighbours and a pure guess.
//
// The A/B (ds §4.7), log/ldir_sf_busy/census_smoke_20260825_1846, two rung-0
// cells of sfb_intraC x alloc.host, pass 11:
//     0x12/0x01  = 4,605,947,155      CLOCKTICKS = 4,605,947,155
//     0x12/0x01  = 4,605,884,145      CLOCKTICKS = 4,605,884,145
// Bit for bit equal in both cells, and 4.606e9 / 2.002 s = 2.301 GHz, which is
// the uncore ratio this run pinned (0x17).  It is the free-running clock.
//
// THE FAILURE MODE IS WHY THIS NOTE IS LONG.  A dead encoding that reads ZERO
// is harmless -- it is obviously nothing.  This one reads a large, stable,
// perfectly plausible number, and divided by the insert count it would have
// said the ingress arbiter was blocked for 100 % of every cycle.  Nothing
// downstream could have caught it; only the CLOCKTICKS slot beside it did.
// DO NOT PROGRAM IT.  Kept defined so the next reader finds this note instead
// of re-deriving the guess.
#define CHA_EV_RxC_EXT_STARVED_UNDOC       0x12  // DEAD: reads CLOCKTICKS
#define UM_RXC_EXT_STARVED_IRQ   0x01  // DEAD -- see above, 2026-08-25

// --- CHA: the ISMQ reject/retry reason sets are ASYMMETRIC -----------------
// CORRECTION to ds §4.2, which says "ISMQ's set-1 only has ANY0 and HA" in a
// way that reads as covering both ISMQ events.  Measured against the PDF:
//   set 1 (0x25 REJECT Table 2-107, 0x2D RETRY Table 2-108, p106): ONLY
//         ANY0 0x01 and HA 0x02.  Bits 2-7 are undefined -- programming
//         SF_VICTIM on an ISMQ set-1 event counts NOTHING, which reads
//         exactly like "the response path never bounced".
//   set 0 (0x24 REJECT Table 2-105, 0x2C RETRY Table 2-106, p105-106): the
//         FULL eight credit reasons, identical to UM_RXC_RETRY0_*.
// ISMQ is the only queue whose set-1 event is truncated this way, and it makes
// mechanical sense: ISMQ carries responses for transactions that already hold
// a CHA entry, so an LLC/SF victim or way conflict cannot apply to them.
#define UM_RXC_ISMQ1_ANY0        0x01
#define UM_RXC_ISMQ1_HA          0x02
#define UM_RXC_ISMQ1_ANY         0x03  // the WHOLE documented set-1 for ISMQ

// --- CHA: TOR sub-events the v2.3 census adds (Tables 2-124/2-125) ---------
// EVICT (0x02), Table 2-124 sheet 6 p121 and Table 2-125 sheet 6 p128,
// verbatim: "SF/LLC Evictions / TOR allocation occurred as a result of SF/LLC
// evictions (came from the ISMQ)".  Its xtra[57:32] is all-don't-care, so it
// is a pure queue-class filter like IPQ/RRQ/WBQ and takes umask_ext 0.
// This is the VICTIM's own TOR entry: `alloc x same`'s posted eviction cost
// can be read straight off it instead of inferred from a class average.
#define TOR_UMASK_EVICT       0x02
// The full 0x35 queue-class bit map, for composing: bit0 IRQ_IA, bit1 EVICT,
// bit2 PRQ_IOSF, bit3 IPQ, bit4 IRQ_NON_IA, bit5 PRQ_NON_IOSF, bit6 RRQ,
// bit7 WBQ.  NOTE that IA (0x01 + xtra 0xC001FF) and IRQ_IA (0x01 + xtra 0)
// are DIFFERENT events: drop the xtra and TOR_UMASK_IA silently becomes
// IRQ_IA.  Same trap on IO (0x04 + xtra) vs PRQ_IOSF (0x04 + no xtra).
#define TOR_UMASK_IRQ_IA      0x01   // 0x01 WITHOUT the xtra qualifier
#define TOR_UMASK_IRQ_NON_IA  0x10

// UNDOCUMENTED, BUT MEASURED: TOR_OCCUPANCY.RRQ.
// Table 2-125 (TOR_OCCUPANCY, 0x36) has NO RRQ (0x40), NO WBQ (0x80) and NO
// ALL (0xFF) row -- sheet 7 of 7 (p129) ends at PRQ_NON_IOSF.  Those three
// exist only for TOR_INSERTS (0x35, Table 2-124 sheet 8, p123).  So
// TOR_OCCUPANCY with umask 0x40 is not in the guide.
// It nevertheless COUNTS on this part: the isolated build of the Q-D run C
// read a residency increment on it that tracked the probe's own Dp50 one for
// one (ds §0's Q-D row).  Same standing as TOR_UMASK_PRQ_NON_IOSF: alive by
// measurement, not by documentation.  Every cell that uses it must carry its
// own self-check -- TOR_INSERTS.RRQ / device-ops ~= 1 (ds §10 item 35) -- and
// any paper sentence built on it must say "undocumented umask, validated by".
#define TOR_UMASK_RRQ_OCC_UNDOC  TOR_UMASK_RRQ

// UPI/IDI request opcodes seen on the RRQ (Table 3-4 p348, values for the
// `opc` field of the TOR filter, xtra[53:43]).  0x504's spelling in the CHA
// table is InvOwn (the UPI-side name is RdInvOwn).
//
// TWO WARNINGS, both from the p344 preamble:
//  * 0x5xx is the RRQ table ONLY.  IRQ opcodes are 0x1xx, ISMQ 0x0xx, IPQ
//    0x7xx, WBQ 0x4xx.  A 0x5xx filter reads zero for core-side demand
//    traffic, so these belong on TOR_*.RRQ and nowhere else.
//  * "The two opcode match fields operate independently and the results are
//    ORed together" -- two different-field opcodes cannot be combined.
// p348 calls RdCur "Typically issued by I/O proxy entities".  Whether a
// CXL.cache device proxied through a CHA arrives as RdCur is what pass 29-31
// MEASURES; it is not a licence to assume it (ds §10 item 38).
#define TOR_XTRA_RRQ_RDCUR     (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x500))
#define TOR_XTRA_RRQ_RDCODE    (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x501))
#define TOR_XTRA_RRQ_INVOWN    (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x504))

// CORRECTION to ds §4.3's reasoning (not to its values).  The ds reads
// "RdCur -> SnpCur -> CmpU" and "RdData -> SnpData -> RspFwd" off Table 3-7
// as two protocol state machines.  Table 3-7 is titled "UPI Opcode Match by
// Message Class": its rows are indexed by the 4-bit opcode and its columns are
// message classes, so two names share a row because they share an ENCODING,
// not because one causes the other.  Read literally it also gives RdData the
// completion RspI (0010), not RspFwd (0100, which is RdInvOwn's row).  The
// opcode VALUES above are correct; the flow inference is not evidence, and
// D1's verdict must rest on the measured per-op counts.

// --- CHA: victims, snoops and snoop responses -----------------------------
// LLC_VICTIMS (0x37, Table 2-90 p97) HAS TWO FIELDS.  umask[15:8] carries the
// state/source bits below; xtra[57:32] carries the homing qualifier
// (0x20 = LOCAL_ONLY, 0x80 = REMOTE_ONLY).  ALL is umask 0x0F **with xtra 0**;
// leaving a stale nonzero xtra behind silently turns it into LOCAL_ALL or
// REMOTE_ALL.  ALL does NOT include the IO (0x10) or IA (0x20) source bits.
#define UM_LLC_VICTIMS_M         0x01
#define UM_LLC_VICTIMS_E         0x02
#define UM_LLC_VICTIMS_S         0x04
#define UM_LLC_VICTIMS_F         0x08
#define UM_LLC_VICTIMS_ALL       0x0F   // program umask_ext = 0 with it
// The two SOURCE bits and the two HOMING qualifiers of the same table
// (llc_counter_smoke ds 2026-09-11 s5.2 G6).  The guide lists IO and IA as
// bare bits ("bxxx1xxxx IO traffic", "bxx1xxxxx IA traffic"); whether they
// count on their own or only ANDed with a state bit is what the smoke's G6
// measures, not something this header asserts.  The homing qualifiers are
// umask_ext values, already shifted: LOCAL_ONLY = xtra bit 5, REMOTE_ONLY =
// xtra bit 7 (Table 2-90 p97).
#define UM_LLC_VICTIMS_IO        0x10
#define UM_LLC_VICTIMS_IA        0x20
#define LLC_VICTIMS_XTRA_LOCAL   (0x20ULL << 32)
#define LLC_VICTIMS_XTRA_REMOTE  (0x80ULL << 32)

// --- LLC_LOOKUP (0x34): the state umask and the request/source/home xtra ---
// Umasks: Table 2-89 p94-96.  xtra bit map: Table 2-74 p83.  Until
// 2026-09-11 these existed only as private copies in eight files
// (pmon_figs.c, bw_pmon.c, ccr_pmon.c, ...), which is why no new pass table
// ever inherited them.  Those copies are unchanged; new code uses these.
//
// THE FILTER EQUATION IS NOT THE USUAL ONE.  p94: "One must always select a
// state or states (in the umask field) to match.  Otherwise, the event will
// count nothing."  Table 2-74 note: "The Request field will be ANDed with
// State and HOM fields."  So a program needs a nonzero state umask, a request
// type bit, a source bit AND a home bit, or it reads a silent zero.  And it
// counts LOOKUPS, not lines: "requests that lookup the cache multiple times
// with multiple increments" (p94).
#define UM_LLC_LOOKUP_I          0x01   // LLC miss
#define UM_LLC_LOOKUP_SF_S       0x02
#define UM_LLC_LOOKUP_SF_E       0x04
#define UM_LLC_LOOKUP_SF_H       0x08   // SF HitMe state
#define UM_LLC_LOOKUP_S          0x10
#define UM_LLC_LOOKUP_E          0x20
#define UM_LLC_LOOKUP_M          0x40
#define UM_LLC_LOOKUP_F          0x80   // folds into S on this part (bw_pmon.c)
#define UM_LLC_LOOKUP_ALL        0xFF
#define UM_LLC_LOOKUP_LLC_ANY    0xF0   // S|E|M|F: resident in the LLC
#define UM_LLC_LOOKUP_SF_ANY     0x0E   // SF_S|SF_E|SF_H: tracked in an L2
// xtra[57:32]; program umask_ext = xtra << LLC_XTRA_SHIFT.  Each macro is
// the bit's value INSIDE xtra; the comment gives its control-register bit.
#define LLC_XTRA_SHIFT            32
#define LLC_XTRA_BIT_DRD          0x0001ULL  // b32 data reads
#define LLC_XTRA_BIT_WRITES       0x0002ULL  // b33 writes, incl. write-backs to
                                             //     the LLC and UC writes; not
                                             //     evict-cleans or invalidates
#define LLC_XTRA_BIT_FLUSH_INV    0x0004ULL  // b34 flush or invalidate
#define LLC_XTRA_BIT_RFO          0x0008ULL  // b35 RFO
#define LLC_XTRA_BIT_CRD          0x0010ULL  // b36 code read
#define LLC_XTRA_BIT_ANY          0x0020ULL  // b37 any request type
#define LLC_XTRA_BIT_LOCAL        0x0040ULL  // b38 local agent, incl. core prefetch
#define LLC_XTRA_BIT_LLC_PREF     0x0080ULL  // b39 LLC prefetch
#define LLC_XTRA_BIT_CORE_PREF    0x0100ULL  // b40 core prefetch
#define LLC_XTRA_BIT_REMOTE_SNP   0x0200ULL  // b41 snoop from a remote agent
#define LLC_XTRA_BIT_REMOTE_NOSNP 0x0400ULL  // b42 non-snoop from a remote agent
#define LLC_XTRA_BIT_LOCAL_HOM    0x0800ULL  // b43 locally homed address
#define LLC_XTRA_BIT_REMOTE_HOM   0x1000ULL  // b44 remotely homed address
                                             // (b45..b56: M2IOSF ports 0..11)
#define LLC_XTRA_HOM_BOTH   (LLC_XTRA_BIT_LOCAL_HOM | LLC_XTRA_BIT_REMOTE_HOM)
#define LLC_XTRA_SRC_ALL    0x1FC0ULL   // b38..b44: every source, both homes
#define LLC_XTRA_ANY_ALL    (LLC_XTRA_BIT_ANY       | LLC_XTRA_SRC_ALL) // 0x1FE0
#define LLC_XTRA_DRD_ALL    (LLC_XTRA_BIT_DRD       | LLC_XTRA_SRC_ALL) // 0x1FC1
#define LLC_XTRA_WR_ALL     (LLC_XTRA_BIT_WRITES    | LLC_XTRA_SRC_ALL) // 0x1FC2
#define LLC_XTRA_FLUSH_ALL  (LLC_XTRA_BIT_FLUSH_INV | LLC_XTRA_SRC_ALL) // 0x1FC4
#define LLC_XTRA_RFO_ALL    (LLC_XTRA_BIT_RFO       | LLC_XTRA_SRC_ALL) // 0x1FC8
#define LLC_XTRA_CRD_ALL    (LLC_XTRA_BIT_CRD       | LLC_XTRA_SRC_ALL) // 0x1FD0
// The guide's own composites, verbatim (Table 2-89 sheet 3, p96).  Its
// MISS_ALL (umask 0x01) and DATA_READ_ALL (umask 0xFF) use the same xtra as
// LLC_XTRA_ANY_ALL / LLC_XTRA_DRD_ALL above.
#define LLC_XTRA_WRITE_LOCAL   0x0842ULL  // writes + local + local_hom
#define LLC_XTRA_WRITE_REMOTE  0x17C2ULL  // writes + every source + remote_hom

// --- WB_PUSH_MTOI (0x56, Table 2-126 p130) --------------------------------
// The CHA received a WbPushMtoI and pushed it into the LLC, or could not and
// pushed it to memory.  The guide defines it for the IDI WbPushMtoI only;
// whether a device ItoMWr maps onto it is what the smoke's G7 asks.
#define UM_WB_PUSH_LLC           0x01
#define UM_WB_PUSH_MEM           0x02

// --- ISMQ opcodes the CHA generates itself on an eviction ------------------
// Table 3-2 p347: 0x01B Victim and 0x031 LLCVictim, both "Only generated by
// CHA".  0x0xx is the ISMQ table only (p344 preamble), so these belong on a
// TOR_INSERTS whose queue class includes the ISMQ (ALL or EVICT).
#define TOR_XTRA_ISMQ_LLCVICTIM  (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x031))  // 0xC18FFF
#define TOR_XTRA_ISMQ_VICTIM     (TOR_XTRA_NOFILT | TOR_XTRA_OPC(0x01B))  // 0xC0DFFF

// Short spellings of the SNOOPS_SENT umasks (0x51) already defined above as
// SNOOPS_SENT_PMON_UMASK_*.  Bit 1 (0x02) is UNDEFINED for 0x51 -- Table 2-121
// jumps ALL 0x01 -> LOCAL 0x04.
#define UM_SNOOPS_SENT_ALL           SNOOPS_SENT_PMON_UMASK_ALL_MASK
#define UM_SNOOPS_SENT_LOCAL         SNOOPS_SENT_PMON_UMASK_LOCAL_MASK
#define UM_SNOOPS_SENT_REMOTE        SNOOPS_SENT_PMON_UMASK_REMOTE_MASK
#define UM_SNOOPS_SENT_BCST_LOCAL    SNOOPS_SENT_PMON_UMASK_BCST_LOCAL_MASK
#define UM_SNOOPS_SENT_BCST_REMOTE   SNOOPS_SENT_PMON_UMASK_BCST_REMOTE_MASK
#define UM_SNOOPS_SENT_DIRECT_LOCAL  SNOOPS_SENT_PMON_UMASK_DIRECT_LOCAL_MASK
#define UM_SNOOPS_SENT_DIRECT_REMOTE SNOOPS_SENT_PMON_UMASK_DIRECT_REMOTE_MASK

// SNOOP_RESP (0x5C, Table 2-122 p114-115) and SNOOP_RESP_LOCAL (0x5D, Table
// 2-123).  The two tables are BIT FOR BIT IDENTICAL, all eight bits -- 0x5D
// only adds "to local CA requests" to each description.  (ds §4.4 lists RSPFWD
// for 0x5D and omits it from 0x5C; the manual defines it for both.)
//
// LANDMINE, MEASURED (project_snoop_resp_umask, snoop_resp_bin_probe
// 2026-07-24): on this SPR 2S part a SnpData that hits an M line lands in
// RSPFWDWB (0x20) and RSPWB (0x10) NEVER fires.  Where a SnpCur hit on M lands
// has not been measured -- that is exactly what ds §5 pass 32 reads, which is
// why it programs the WB pair and the FWD pair side by side.
#define UM_SNOOP_RESP_RSPI          0x01
#define UM_SNOOP_RESP_RSPS          0x02
#define UM_SNOOP_RESP_RSPIFWD       0x04
#define UM_SNOOP_RESP_RSPSFWD       0x08
#define UM_SNOOP_RESP_RSPWB         0x10
#define UM_SNOOP_RESP_RSPFWDWB      0x20
#define UM_SNOOP_RESP_RSPCNFLCT     0x40
#define UM_SNOOP_RESP_RSPFWD        0x80   // defined for BOTH 0x5C and 0x5D
#define UM_SNOOP_RESP_FWD_ANY       0x0C   // RSPIFWD | RSPSFWD
#define UM_SNOOP_RESP_WB_ANY        0x30   // RSPWB | RSPFWDWB

// --- CHA: MISC / MISC2 / DIRECT_GO / PMM_QOS (p90-98) ---------------------
// MISC (0x39): bit 1 is WC_ALIASING and bit 2 is UNDEFINED, so the pair below
// is not contiguous.
#define UM_MISC_RSPI_WAS_FSE        0x01
#define UM_MISC_WC_ALIASING         0x02
#define UM_MISC_RFO_HIT_S           0x08
#define UM_MISC_CV0_PREF_VIC        0x10  // CV0 prefetch victim (Table 2-91)
#define UM_MISC_CV0_PREF_MISS       0x20  // CV0 prefetch miss   (Table 2-91)
// MISC2 (0x6A): GOTRCK_IN (0x02) sits between the two the census uses.
#define UM_MISC2_GOTRK_INSERT       0x01
#define UM_MISC2_GOTRCK_IN          0x02
#define UM_MISC2_RMW_LATE_SF_INSERT 0x04
#define UM_MISC2_RMW_SF_LATE_CV     0x08
#define UM_MISC2_RMW_LLC_LATE_CV    0x10
#define UM_MISC2_GT_ONE_AKC_CRD     0x20

// DIRECT_GO (0x6E, Table 2-79 p90) and DIRECT_GO_OPC (0x6D, Table 2-80).
// THE MANUAL GIVES THESE NO DESCRIPTIONS AT ALL -- every Description cell and
// both Definition bullets are EMPTY.  The names below are the manual's
// symbols; any meaning attached to them (e.g. "D2C = direct-to-core, so a
// non-core requester cannot take one") is an INFERENCE FROM THE SYMBOL and
// must be labelled as such in prose.  ds §6.2 D5 rests on the counts, not on
// a definition, and a count says which path was taken, never how long it took
// (ds §10 item 37).
#define UM_DIRECT_GO_HA_TOR_DEALLOC     0x01
#define UM_DIRECT_GO_HA_SUPPRESS_NO_D2C 0x02
#define UM_DIRECT_GO_HA_SUPPRESS_DRD    0x04
#define UM_DIRECT_GO_OPC_EXTCMP            0x01
#define UM_DIRECT_GO_OPC_PULL              0x02
#define UM_DIRECT_GO_OPC_GO                0x04
#define UM_DIRECT_GO_OPC_GO_PULL           0x08
#define UM_DIRECT_GO_OPC_FAST_GO           0x10
#define UM_DIRECT_GO_OPC_FAST_GO_PULL      0x20
#define UM_DIRECT_GO_OPC_NOP               0x40
#define UM_DIRECT_GO_OPC_IDLE_DUE_SUPPRESS 0x80
#define UM_DIRECT_GO_OPC_FAST_ANY          0x30  // FAST_GO | FAST_GO_PULL
#define UM_DIRECT_GO_OPC_SLOW_ANY          0x0E  // GO | GO_PULL | PULL

// PMM_QOS (0x66, Table 2-96 p100) -- seven umasks, descriptions all empty.
// This host has NO PMM, so the three throttle/reject bits MUST read 0; a
// nonzero reading is a throttle other than the one under test and voids the
// cell rather than adding a finding.
#define UM_PMM_QOS_SLOW_INSERT      0x01
#define UM_PMM_QOS_DDR4_FAST_INSERT 0x02
#define UM_PMM_QOS_THROTTLE         0x04
#define UM_PMM_QOS_REJ_IRQ          0x08
#define UM_PMM_QOS_THROTTLE_PRQ     0x10
#define UM_PMM_QOS_THROTTLE_IRQ     0x20
#define UM_PMM_QOS_SLOWTORQ_SKIP    0x40
#define UM_PMM_QOS_IRQ_ANY          0x28  // REJ_IRQ | THROTTLE_IRQ

// --- CHA: the iMC-facing counters (Table 2-98 p101, Table 2-127 p130) -----
// Both credit-empty events select a memory controller, MC0..MC5 on bits 0..5,
// so 0x3F is "any of the six" -- verified for READ_NO_CREDITS (0x58) and
// WRITE_NO_CREDITS (0x5A) alike.
#define UM_WRITE_NO_CREDITS_ANY     0x3F
// IMC_READS_COUNT (0x59): NORMAL 0x01, PRIORITY (ISOCH) 0x02.
// IMC_WRITES_COUNT (0x5B): FULL 0x01 is FULL-LINE NON-ISOCH ONLY.  Partial
// (0x02), ISOCH-full (0x04) and ISOCH-partial (0x08) are separate bits, so
// 0x01 is NOT "all writes into the iMC".  A dirty 64 B line written back is a
// full line, which is why ds §6.2 D2 can normalise on it -- but the caveat
// travels with the number.
#define UM_IMC_READS_NORMAL         0x01
#define UM_IMC_READS_PRIORITY       0x02
#define UM_IMC_WRITES_FULL          0x01
#define UM_IMC_WRITES_PARTIAL       0x02

// =============================================================
// CMS (COMMON MESH STOP) EVENTS -- Table 2-1 p39-40, descriptions p41-79.
//
// THEY ARE PROGRAMMED IN THE CHA BOX.  p38: "This common mesh stop event list
// is available in the CHA, M2PCIe and M3 Intel UPI".  So every CMS pass here
// is automatically a SOCKET-WIDE CENSUS: plat_cha_program() writes all boxes
// on both sockets, so CHA X's tile, CHA Y's tile and the other thirty come
// back in one window.  (M2M is explicitly NOT a plain copy of this list --
// p38 says its common-mesh-stop events need an extra programming bit.  We do
// not program M2M.)
//
// TWO CAVEATS THAT TRAVEL WITH EVERY NUMBER FROM THEM:
//  1. THE COUNTER RESTRICTION IS UNKNOWN.  Table 2-1's "Ctrs" column is blank
//     for all ~70 rows and every per-event body prints "Register Restrictions
//     :" with nothing after the colon.  That is not "any counter" -- it is no
//     evidence either way.  This repo has already been bitten by two occupancy
//     events aliasing onto counter 0 in one group (see the withdrawal note on
//     TOR_UMASK_PRQ_NON_IOSF).  Rule adopted: an occupancy-class CMS event
//     goes in SLOT 0 and never shares a group with a second occupancy event.
//     bw_pmon's `sfb_cms_slot_ab` group is the A/B that would relax it.
//  2. A CMS reading is a per-TILE figure, and there is no CHA-id -> (x,y) map
//     and no core -> tile map.  It answers "does this socket bounce or
//     throttle at all, and on which CHA ids", NEVER "on the hops between the
//     probe and CHA X" (ds §10 item 25).
// =============================================================

// --- CMS vertical egress (TxR_VERT), Table 2-1 p39-40 ---------------------
// The *0 and *1 suffix here is a RING SPLIT: the *0 event carries AD/AK/BL/IV
// for both agents, the *1 event carries ONLY AKC.  (The same suffix on the
// STALL events below means something else entirely -- see there.)
#define CMS_EV_TxR_VERT_OCCUPANCY0     0x90
#define CMS_EV_TxR_VERT_OCCUPANCY1     0x91
#define CMS_EV_TxR_VERT_INSERTS0       0x92
#define CMS_EV_TxR_VERT_INSERTS1       0x93
#define CMS_EV_TxR_VERT_CYCLES_FULL0   0x94
#define CMS_EV_TxR_VERT_CYCLES_FULL1   0x95
#define CMS_EV_TxR_VERT_CYCLES_NE0     0x96
#define CMS_EV_TxR_VERT_CYCLES_NE1     0x97
#define CMS_EV_TxR_VERT_NACK0          0x98
#define CMS_EV_TxR_VERT_NACK1          0x99
#define CMS_EV_TxR_VERT_STARVED0       0x9A
#define CMS_EV_TxR_VERT_STARVED1       0x9B
#define CMS_EV_TxR_VERT_ADS_USED       0x9C  // AD/BL umasks ONLY (Table 2-51)
#define CMS_EV_TxR_VERT_BYPASS         0x9D
#define CMS_EV_TxR_VERT_BYPASS_1       0x9E

// --- CMS horizontal egress (TxR_HORZ), Tables 2-43..2-50 p64-68 ----------
#define CMS_EV_TxR_HORZ_OCCUPANCY      0xA0
#define CMS_EV_TxR_HORZ_INSERTS        0xA1
#define CMS_EV_TxR_HORZ_CYCLES_FULL    0xA2
#define CMS_EV_TxR_HORZ_CYCLES_NE      0xA3
#define CMS_EV_TxR_HORZ_NACK           0xA4
#define CMS_EV_TxR_HORZ_STARVED        0xA5  // DIFFERENT umasks -- see below
#define CMS_EV_TxR_HORZ_ADS_USED       0xA6  // AD/BL umasks ONLY (Table 2-43)
#define CMS_EV_TxR_HORZ_BYPASS         0xA7

// --- CMS ring behaviour ---------------------------------------------------
#define CMS_EV_RING_BOUNCES_VERT       0xAA
#define CMS_EV_RING_SINK_STARVED_VERT  0xAB
#define CMS_EV_RING_BOUNCES_HORZ       0xAC
#define CMS_EV_RING_SINK_STARVED_HORZ  0xAD
#define CMS_EV_RING_SRC_THRTL          0xAE
#define CMS_EV_DISTRESS_ASSERTED       0xAF
#define CMS_EV_VERT_RING_AD_IN_USE     0xB0
#define CMS_EV_VERT_RING_AK_IN_USE     0xB1
#define CMS_EV_VERT_RING_BL_IN_USE     0xB2
#define CMS_EV_VERT_RING_IV_IN_USE     0xB3
#define CMS_EV_VERT_RING_AKC_IN_USE    0xB4
#define CMS_EV_VERT_RING_TGC_IN_USE    0xB5
#define CMS_EV_HORZ_RING_AD_IN_USE     0xB6
#define CMS_EV_HORZ_RING_AK_IN_USE     0xB7
#define CMS_EV_HORZ_RING_BL_IN_USE     0xB8
#define CMS_EV_HORZ_RING_IV_IN_USE     0xB9
#define CMS_EV_EGRESS_ORDERING         0xBA  // NOT part of the ring family
#define CMS_EV_HORZ_RING_AKC_IN_USE    0xBB
#define CMS_EV_CMS_CLOCKTICKS          0xC0

// --- CMS credit acquisition / occupancy, Table 2-1 p39 -------------------
// CORRECTION to ds §4.5, which writes this block as "AG0_AD_* / AG0_BL_* /
// AG1_AD_* / AG1_BL_* over 0x80-0x8F".  The manual interleaves by MESSAGE
// CLASS FIRST, so agent and class do not run in that order:
//     0x80-0x83  AG0 AD  (ACQUIRED0, ACQUIRED1, OCCUPANCY0, OCCUPANCY1)
//     0x84-0x87  AG1 AD  (same four)
//     0x88-0x8B  AG0 BL  (same four)
//     0x8C-0x8F  AG1 BL  (same four)
// Walking 0x80..0x8F on the ds's assumed order mislabels eight of sixteen.
#define CMS_EV_AG0_AD_CRD_ACQUIRED0    0x80
#define CMS_EV_AG0_AD_CRD_ACQUIRED1    0x81
#define CMS_EV_AG0_AD_CRD_OCCUPANCY0   0x82
#define CMS_EV_AG0_AD_CRD_OCCUPANCY1   0x83
#define CMS_EV_AG1_AD_CRD_ACQUIRED0    0x84
#define CMS_EV_AG1_AD_CRD_ACQUIRED1    0x85
#define CMS_EV_AG1_AD_CRD_OCCUPANCY0   0x86
#define CMS_EV_AG1_AD_CRD_OCCUPANCY1   0x87
#define CMS_EV_AG0_BL_CRD_ACQUIRED0    0x88
#define CMS_EV_AG0_BL_CRD_ACQUIRED1    0x89
#define CMS_EV_AG0_BL_CRD_OCCUPANCY0   0x8A
#define CMS_EV_AG0_BL_CRD_OCCUPANCY1   0x8B
#define CMS_EV_AG1_BL_CRD_ACQUIRED0    0x8C
#define CMS_EV_AG1_BL_CRD_ACQUIRED1    0x8D
#define CMS_EV_AG1_BL_CRD_OCCUPANCY0   0x8E
#define CMS_EV_AG1_BL_CRD_OCCUPANCY1   0x8F

// --- CMS egress stalls for want of a transgress credit, 0xD0-0xD7 --------
// CORRECTION to ds §4.5, which writes this block as
// "STALL0_NO_TxR_HORZ_CRD_AD_AG0.. = 0xD0-0xD7", i.e. eight STALL0 events
// indexed AG0..AG7.  That family does not exist: there are only AG0 and AG1,
// and the block is three binary axes with STALL0/STALL1 in the LOW bit.
// Bit0 = STALL0/STALL1, bit1 = AG0/AG1, bit2 = AD/BL.
//
// AND THE 0/1 SUFFIX MEANS THE TRANSGRESS HALF, not a ring: a STALL0 event's
// umask selects transgress 0-7 and a STALL1 event's selects transgress 8-15.
// So covering all sixteen transgresses needs BOTH events on two counters, and
// 0xFF on a STALL1 event is transgress 8-15 only.
#define CMS_EV_STALL0_NO_TxR_HORZ_CRD_AD_AG0 0xD0
#define CMS_EV_STALL1_NO_TxR_HORZ_CRD_AD_AG0 0xD1
#define CMS_EV_STALL0_NO_TxR_HORZ_CRD_AD_AG1 0xD2
#define CMS_EV_STALL1_NO_TxR_HORZ_CRD_AD_AG1 0xD3
#define CMS_EV_STALL0_NO_TxR_HORZ_CRD_BL_AG0 0xD4
#define CMS_EV_STALL1_NO_TxR_HORZ_CRD_BL_AG0 0xD5
#define CMS_EV_STALL0_NO_TxR_HORZ_CRD_BL_AG1 0xD6
#define CMS_EV_STALL1_NO_TxR_HORZ_CRD_BL_AG1 0xD7

// --- CMS ingress from the mesh (RxR), 0xE0-0xE6, Tables 2-30..2-34 p56-59
// RxR is the CMS's OWN buffer -- where a message sits ON the mesh before it
// enters the CHA.  It is NOT RxC (ds §2): RxC is the CHA's ingress queue, one
// hop later.  Column names never abbreviate either of them to "ingress".
#define CMS_EV_RxR_OCCUPANCY           0xE0
#define CMS_EV_RxR_INSERTS             0xE1
#define CMS_EV_RxR_BYPASS              0xE2
#define CMS_EV_RxR_CRD_STARVED         0xE3
#define CMS_EV_RxR_CRD_STARVED_1       0xE4  // NO umask table at all (p58)
#define CMS_EV_RxR_BUSY_STARVED        0xE5  // SHORT umask list -- see below
#define CMS_EV_MISC_EXTERNAL           0xE6

// --- CMS umasks: the message class ---------------------------------------
// Shared by RxR_OCCUPANCY / _INSERTS / _BYPASS / _CRD_STARVED and by the
// TxR_HORZ_* family.  AD_ALL / BL_ALL are credited + uncredited in one bit
// pattern, which is what a "how much AD traffic" question wants.
#define UM_CMS_AD_UNCRD          0x01
#define UM_CMS_AK                0x02
#define UM_CMS_BL_UNCRD          0x04
#define UM_CMS_IV                0x08
#define UM_CMS_AD_CRD            0x10
#define UM_CMS_AD_ALL            0x11
#define UM_CMS_BL_CRD            0x40
#define UM_CMS_BL_ALL            0x44
#define UM_CMS_AKC_UNCRD         0x80
// THREE EVENTS DEPART FROM THAT TABLE.  Each departure is a silent zero or a
// mislabel if the blanket set is used:
//  * TxR_HORZ_STARVED (0xA5, Table 2-50 p68): AD_ALL is 0x01 and BL_ALL is
//    0x04 here.  Programming 0x11 on it selects two unrelated bits.
#define UM_CMS_STARVED_AD_ALL    0x01
#define UM_CMS_STARVED_BL_ALL    0x04
//  * RxR_OCCUPANCY (0xE0, Table 2-34 p59): BL_CRD is 0x20, not 0x40 -- and
//    the same table still gives BL_ALL as 0x44, which is internally
//    inconsistent.  The manual is the authority; do not silently "fix" it.
//
//    CORRECTED 2026-08-26 (block P6).  The old note here said this "only
//    matters if someone reaches for credited-only BL occupancy".  That is
//    wrong and it mattered to the census's own slot: 0x44 on THIS table is
//    BL_UNCRD (0x04) plus bit 6, and bit 6 has no row in Table 2-34 at all --
//    so a BL_ALL occupancy programmed as 0x44 MISSES credited BL entirely.
//    Build it from the two rows that are individually unambiguous instead.
//    The sibling RxR_INSERTS (0xE1, Table 2-33 p58) is NOT affected: there
//    BL_CRD really is 0x40 and BL_ALL = 0x44 is self-consistent.
#define UM_CMS_RXR_OCC_BL_CRD    0x20
#define UM_CMS_RXR_OCC_BL_ALL    0x24   // BL_UNCRD | BL_CRD, per Table 2-34
//  * RxR_BUSY_STARVED (0xE5, Table 2-30 p56) has only SIX rows: AD_UNCRD,
//    BL_UNCRD, AD_CRD, AD_ALL, BL_CRD, BL_ALL.  There is NO AK (0x02), NO IV
//    (0x08) and NO 0x80 row.
// Naming note: bit 7 of RxR_CRD_STARVED (0xE3, p58) is called IFV, not
// AKC_UNCRD.  Same value, different symbol.

// --- CMS umasks: the vertical agent/class (TxR_VERT *0 variants) ---------
#define UM_CMS_VERT_AD_AG0       0x01
#define UM_CMS_VERT_AK_AG0       0x02
#define UM_CMS_VERT_BL_AG0       0x04
#define UM_CMS_VERT_IV_AG0       0x08
#define UM_CMS_VERT_AD_AG1       0x10
#define UM_CMS_VERT_AK_AG1       0x20
#define UM_CMS_VERT_BL_AG1       0x40
// BOTH AGENTS AT ONCE.  Verified against every *0 table this repo programs --
// TxR_VERT_INSERTS0 (Table 2-58 p73), TxR_VERT_OCCUPANCY0 (2-62 p74),
// TxR_VERT_CYCLES_FULL0 (2-54 p70) and TxR_VERT_STARVED0 (2-64 p76): all four
// give AD_AG0 as bxxxxxxx1 and AD_AG1 as bxxx1xxxx, so the field is a plain
// bitmask and 0x11 selects both.  UNLIKE the horizontal family, the vertical
// STARVED event does NOT re-map its low bits (contrast UM_CMS_STARVED_AD_ALL),
// so one constant serves all four.
//
// WHY IT EXISTS (egress ds 2026-08-26 §3.1).  Which CMS agent a CORE injects
// on is not documented anywhere, so a vertical-egress pass programmed on
// AD_AG0 alone can read a flat zero for a tile that is in fact saturated --
// and a zero there would be read as "the core's egress is not the wait".
// Pass 21 therefore counts both agents; pass 37 splits them to say which.
#define UM_CMS_VERT_AD_ALL       0x11
// ... and the same for the DATA ring, for the same reason.  Bit 2 is BL_AG0 and
// bit 6 is BL_AG1 in every *0 table, so 0x44 selects both.
// NUMERIC COINCIDENCE, NOT A SHARED MEANING: UM_CMS_BL_ALL is also 0x44, but
// there it is BL_CRD (0x40) | BL_UNCRD (0x04) on the horizontal/RxR family.
// Same bits, different decomposition -- keep the two symbols apart so a reader
// can tell which table a slot was programmed from.
#define UM_CMS_VERT_BL_ALL       0x44
// the *1 variants carry the AKC ring only
#define UM_CMS_VERT1_AKC_AG0     0x01
#define UM_CMS_VERT1_AKC_AG1     0x02

// --- CMS umasks: ring direction (the *_RING_*_IN_USE family, p51, p77-79)
// These count messages PASSING THROUGH this tile as well as ones sourced or
// sunk here, so they are a UTILISATION figure and never a latency (ds §10
// item 28).  Vertical spelling is UP/DN, horizontal is LEFT/RIGHT; the bit
// positions are the same.
#define UM_CMS_RING_LEFT_EVEN    0x01   // vertical spelling: UP_EVEN
#define UM_CMS_RING_LEFT_ODD     0x02   //                    UP_ODD
#define UM_CMS_RING_RIGHT_EVEN   0x04   //                    DN_EVEN
#define UM_CMS_RING_RIGHT_ODD    0x08   //                    DN_ODD
#define UM_CMS_RING_ALL          0x0F
// THE IV RING IS ONE RING (Table 2-70 p78, verbatim: "There is only 1 IV ring.
// Therefore, if one wants to monitor the 'Even' ring, they should select both
// UP_EVEN and DN_EVEN").  So 0x05 -- not 0x0F -- is the whole IV ring; 0x0F
// would count it twice.  The horizontal twin (0xB9) names the same two bits
// LEFT and RIGHT.
#define UM_CMS_RING_IV_ALL       0x05

// --- CMS umasks: bounce / sink-starved -----------------------------------
// RING_BOUNCES_HORZ (0xAC) has AD/AK/BL/IV and nothing else; the VERT twin
// (0xAA) adds AKC at 0x10, and RING_SINK_STARVED_HORZ (0xAD) adds AK_AG1 at
// 0x20 (bit 5 -- bit 4 is undefined there).  The two families are NOT
// symmetric, so only the low four bits are safe to share.
#define UM_CMS_BOUNCE_AD         0x01
#define UM_CMS_BOUNCE_AK         0x02
#define UM_CMS_BOUNCE_BL         0x04
#define UM_CMS_BOUNCE_IV         0x08
#define UM_CMS_BOUNCE_AD_BL      0x05   // the two classes this experiment moves

// --- CMS umasks: DISTRESS_ASSERTED (0xAF, p50) ---------------------------
// p50, verbatim: "Counts the number of cycles either the local or incoming
// distress signals are asserted"; and for VERT: "If IRQ egress is full, then
// agents will throttle outgoing AD IDI transactions."  THAT SENTENCE IS THE
// POINT of ds §6.2 U5 -- an ACTIVE THROTTLE keyed on one CHA's ingress being
// full is a different mechanism from a congested mesh, and both have counters.
// Who "agents" means is NOT defined anywhere in the guide (ds §10 item 30), so
// U5's verdict rests on the N = 4 vs N = 16 control, not on this sentence.
#define UM_CMS_DISTRESS_VERT           0x01
#define UM_CMS_DISTRESS_HORZ           0x02
#define UM_CMS_DISTRESS_DPT_LOCAL      0x04
#define UM_CMS_DISTRESS_DPT_NONLOCAL   0x08
#define UM_CMS_DISTRESS_PMM_LOCAL      0x10
#define UM_CMS_DISTRESS_PMM_NONLOCAL   0x20
#define UM_CMS_DISTRESS_DPT_STALL_IV   0x40
#define UM_CMS_DISTRESS_DPT_STALL_NOCRD 0x80

// --- CMS umasks: egress ordering, credits and misc -----------------------
#define UM_CMS_EGR_ORD_IV_SNOOPGO_UP   0x01
#define UM_CMS_EGR_ORD_IV_SNOOPGO_DN   0x04
#define UM_CMS_EGR_ORD_IV_ANY          0x05
#define UM_CMS_MISC_EXT_MBE_INST0      0x01
#define UM_CMS_MISC_EXT_MBE_INST1      0x02
#define UM_CMS_MISC_EXT_MBE_ANY        0x03
// The credit and stall events index a TRANSGRESS, one bit per transgress in
// the umask byte: TGR0-7 on the ACQUIRED0/OCCUPANCY0/STALL0 events, TGR8-15 on
// the *1 twins.  0xFF is "any of that event's eight".
#define UM_CMS_TGR_ALL           0xFF
// RING_SRC_THRTL (0xAE) has NO umask table and an EMPTY definition (p56).
// 0x00 is tried first and 0x01 second (ds §4.5); whichever reads nonzero goes
// into the manifest.  Several other CMS events also have empty definitions --
// CMS_CLOCKTICKS, MISC_EXTERNAL, both RING_SINK_STARVED_*.
#define UM_CMS_SRC_THRTL_TRY0    0x00
#define UM_CMS_SRC_THRTL_TRY1    0x01

// =============================================================
// CHA FILTER0 -- the per-CHA thread/core-ID filter.
//
// WHY IT MATTERS HERE: without it every `*_per_ins` this experiment reports is
// a CLASS AVERAGE over every core hitting that CHA (ds §10 item 3), and in a
// cell where sixteen pressure cores hammer one slice the probe's own share is
// ~1/1000 of the total.  FILTER0 is the only way to ask what the PROBE's own
// request did.
//
// REGISTER FACTS, all verified against the PDF:
//  * ONE filter register per CHA, at offset 0xE of its 16-MSR window (Table
//    1-9 p19-21 enumerates CHA 0 Extra = 0x200E ... CHA 59 = 0x23BE).  There
//    is NO FILTER1 on this part -- the Skylake-SP FILTER1 role moved into the
//    control register's extended umask, CTL[63:32] (Table 2-72 p81).  A ds
//    carried over from SKX that programs FILTER1 is wrong here.
//  * The register is 32 bits (Figure 2-4 p84), not 64.  tid is bits [9:0]:
//    [9:3] Core-ID, [2:0] Thread.  Bits 31:9 are "Reserved. SW must set to 0
//    else behavior is undefined."
//  * BOTH halves are needed (p84): "the control register's .tid_en bit must be
//    set to 1 AND the tid field in the FILTER register filled out."  Setting
//    one without the other is the classic silent zero.  With .tid_en = 0 "the
//    specified counter will count ALL events", so a stale nonzero FILTER0 is
//    harmless only while every slot has tid_en clear -- which is exactly the
//    kind of "harmless until it isn't" that ds §9 rule 1 refuses to rely on.
//  * p84: "Any of the CHA events may be filtered by thread/core-ID", and
//    "Only one of these filtering criteria may be applied at a time" -- one
//    tid per CHA per window, which is why ds §5 gives passes 6/7 to the probe
//    core and pass 8 to a pressure core instead of one pass to both.
//
// THE BLOCKING GAP FOR THE DEVICE ROWS (ds §10 item 24).  Table 2-75's tid
// description ends mid-sentence: "To filter on a source/destination other than
// an iA core, set Core-ID to one of the following and set TID to 0:" -- and
// the list that should follow is MISSING from the document.  So this manual
// gives no way to aim FILTER0 at the IIO/PRQ or at the CXL device agent.  The
// device's traffic is separated by the TOR umask (PRQ_NON_IOSF) instead, and
// no tid pass is written for a device requester.
//
// IT IS STICKY AND SILENT.  FILTER0 is not cleared by programming the
// counters and survives process exit; a later reader -- `perf` included --
// then gets one core's counts with no error anywhere.  Same family as the MSR
// 0x2ff0 freeze trap.  plat_cha_program() therefore writes FILTER0 on EVERY
// call (the tid when one is asked for, zero when not) and plat_cha_close()
// writes zero again.
// =============================================================
#define CHA_FILTER0_OFFSET          0xE
#define CHA_FILTER0_TID_THREAD_MASK 0x7u        // tid[2:0] = thread
#define CHA_FILTER0_TID_CORE_SHIFT  3           // tid[9:3] = core-ID
#define CHA_FILTER0_TID_MASK        0x3FFu      // tid[9:0]; 31:9 must be 0
// The per-slot control bit that switches the filter on.  Same bit
// TOR_INSERT_PMON_CTL_TID_EN_MASK names above, spelled here so a caller that
// is not programming a TOR event does not have to reach for a TOR macro.
#define CHA_PMON_CTL_TID_EN_MASK    0x0000000000010000ULL
// Build the tid field from a socket-scoped core-ID and a thread id.
#define CHA_FILTER0_TID(core, thr) \
    ((((uint32_t)(core) << CHA_FILTER0_TID_CORE_SHIFT) \
      | ((uint32_t)(thr) & CHA_FILTER0_TID_THREAD_MASK)) & CHA_FILTER0_TID_MASK)

#endif // __PLAT_MSR_H__
