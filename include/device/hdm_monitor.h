/**
 * File: include/device/hdm_monitor.h
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-06-26
 * Description:
 *   Host mirror of the FPGA HDM-AXI access monitor (the 4th avmm_arb slave,
 *   added for the unified event trace). Offsets mirror avmm_arb_pkg.sv
 *   (HDM_BASE_ADDR) and hdm_monitor_pkg.sv (frame offsets + hdm_evt_t
 *   packing). This is a HAND-SYNCED register map — there is no codegen, so a
 *   silent drift from the RTL package misreads every beat. Keep this header
 *   adjacent to hdm_monitor_pkg.sv in review.
 *
 *   Unified event trace: doc/specs/done/2026-06-26-unified-event-trace-host.md
 *
 * IMPORTANT — access width:
 *   Every register is 64-bit and 8-byte aligned. The host MUST use 64-bit
 *   MMIO (avmm_mem_read64 / avmm_mem_write64); 32-bit sub-word accesses are
 *   silently dropped by the PCIe-to-AVMM bridge.
 */
#ifndef __HDM_MONITOR_H__
#define __HDM_MONITOR_H__

#include <stdint.h>

/* Frame base + offsets (mirror avmm_arb_pkg.sv HDM_BASE_ADDR=0x300 and
 * hdm_monitor_pkg.sv HDM_OFF_*). The HDM monitor has no per-frame CTRL: it is
 * gated by the global run-control in the CLST 0x080 block, same as the CLST
 * channels. No DBQ word — the HDM AXI bus has no AXI-ST sidebands. */
#define HDM_BASE          0x300u
#define HDM_OFF_STATUS    0x08u   /* RO: [2:0] state, [8] beat_valid, [63:32] seq */
#define HDM_OFF_DATA_LO   0x10u   /* RO: hdm_evt_t non-ts bits (V[62:0])          */
#define HDM_OFF_DATA_HI   0x18u   /* RO: {ts[47:0], 16'h0}                        */
#define HDM_OFF_BEAT_DONE 0x28u   /* WO: write 1 to pop the current beat          */

/* Optional address-range filter (mirrors hdm_monitor_pkg.sv). The window is in
 * HDM DEVICE-OFFSET line space (a{r,w}addr[51:6]), NOT the CXL PA — supply a
 * device-offset window (discover empirically). addr_en=0 (default) = all pass. */
#define HDM_OFF_FILT_CTRL     0x30u   /* RW: [0] addr_en                              */
#define HDM_OFF_FILT_START    0x38u   /* RW: [51:0] 64B-aligned device-offset byte addr */
#define HDM_OFF_FILT_LEN      0x40u   /* RW: [31:0] window length in cache lines       */
#define HDM_FILT_CTRL_ADDR_EN (1u << 0)

/* AXI phase of the captured beat (hdm_phase_e in hdm_monitor_pkg.sv). */
enum { HDM_PH_AR = 0, HDM_PH_R = 1, HDM_PH_AW = 2, HDM_PH_B = 3 };

/* One decoded HDM-AXI beat. */
typedef struct {
    uint64_t ts;       /* 48-bit shared timestamp (ns = ts / 0.4)             */
    uint8_t  phase;    /* HDM_PH_AR / R / AW / B                              */
    uint64_t addr;     /* a{r,w}addr[51:6] — 46-bit HDM device line address   */
    uint16_t id;       /* a{r,w}id / {r,b}id (12-bit field; tap is 8-bit)      */
    uint8_t  resp;     /* rresp / bresp, valid on R / B phases                 */
    uint8_t  wpartial; /* AW only: 1 if wstrb != all-ones (partial-line write) */
} hdm_evt_t;

/* DATA_LO packing (mirror hdm_monitor_pkg.sv hdm_data_lo(); the leftmost field
 * of the packed struct is the MSB):
 *   [62]    wpartial
 *   [61:60] resp
 *   [59:48] id
 *   [47:2]  addr      (46 bits, a{r,w}addr[51:6])
 *   [1:0]   phase
 * DATA_HI = {ts[47:0], 16'h0}  ->  ts lives at [63:16]. */
static inline void hdm_decode(uint64_t lo, uint64_t hi, hdm_evt_t *o)
{
    o->phase    = (uint8_t)(lo & 0x3u);
    o->addr     = (lo >> 2)  & 0x3FFFFFFFFFFFULL;   /* 46 bits */
    o->id       = (uint16_t)((lo >> 48) & 0xFFFu);
    o->resp     = (uint8_t)((lo >> 60) & 0x3u);
    o->wpartial = (uint8_t)((lo >> 62) & 0x1u);
    o->ts       = (hi >> 16) & 0xFFFFFFFFFFFFULL;   /* 48 bits */
}

#endif /* __HDM_MONITOR_H__ */
