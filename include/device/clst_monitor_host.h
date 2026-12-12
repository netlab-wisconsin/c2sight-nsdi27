/**
 * File: include/device/clst_monitor_host.h
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-05-20
 * Description:
 *   Host driver for the CLST (Cache Line Status Tracker) monitor.
 *
 *   Matches the per-channel 64-bit register map documented in
 *   fpga/cxl_monitor/.../traffic_monitor/doc/host_guide.md §3 and
 *   implemented in fpga/cxl_monitor/.../traffic_monitor/clst_monitor.sv.
 *
 *   All registers are 64-bit and 8-byte aligned. Use rd64 / wr64 only;
 *   32-bit sub-word accesses are silently dropped or read back zero.
 */
#ifndef __CLST_MONITOR_HOST_H__
#define __CLST_MONITOR_HOST_H__

#include <stdint.h>
#include <stdio.h>
#include "device/avmm.h"

/* ====================================================================== */
/* Address map (BAR offsets)                                              */
/* ====================================================================== */
#define CLST_BASE_ADDR        0x100u
#define CLST_CH_STRIDE        0x40u
#define CLST_NUM_CHANNELS     4
#define CLST_CH_BASE(ch)      (CLST_BASE_ADDR + (uint32_t)(ch) * CLST_CH_STRIDE)

/* Per-channel register offsets (relative to CLST_CH_BASE(ch)). */
#define CLST_OFF_CTRL         0x00u   /* WO */
#define CLST_OFF_STATUS       0x08u   /* RO: [2:0] state, [8] beat_valid, [63:32] beat_seq */
#define CLST_OFF_TDATA_LO     0x10u   /* RO: tdata[63:0] */
#define CLST_OFF_TDATA_HI     0x18u   /* RO: {ts[47:0], 8'h0, tdata[71:64]} */
#define CLST_OFF_DBQ_DATA     0x20u   /* RO: {dbq_data_1, dbq_data_0} */
#define CLST_OFF_BEAT_DONE    0x28u   /* WO: write 1 to release current beat */
#define CLST_OFF_DBG_RB       0x30u   /* RO: [10:0] occupancy, [16] full, [17] empty, [31:24] drops */
#define CLST_OFF_DBG_FSM      0x38u   /* RO: [2:0] state, [31:8] push_count, [63:32] pop_count */

/* CTRL command codes (writedata[1:0]). */
#define CLST_CMD_NOP          0u
#define CLST_CMD_START        1u
#define CLST_CMD_STOP         2u
#define CLST_CMD_RESET        3u

/* ====================================================================== */
/* Global register block (broadcasts to all 4 channels).                  */
/* Writing CTRL here strobes every channel in the same CSR cycle, so the  */
/* shared timer and per-beat timestamps stay aligned across channels.     */
/* Per-channel CTRL (0x100+) is still honored and OR-merged.              */
/* ====================================================================== */
#define CLST_GLOBAL_BASE        0x80u
#define CLST_OFF_GLOBAL_CTRL    (CLST_GLOBAL_BASE + 0x00u) /* WO: {NOP,START,STOP,RESET} broadcast */
#define CLST_OFF_GLOBAL_STATUS  (CLST_GLOBAL_BASE + 0x08u) /* RO: [0] running */
#define CLST_OFF_GLOBAL_TIMER   (CLST_GLOBAL_BASE + 0x10u) /* RO: live 48b shared cycle counter */

/* ====================================================================== */
/* Global ingress filter (hardware). Beats are dropped at push time so      */
/* filtered traffic never consumes ring-buffer space. Shared by all 4       */
/* channels. Program before global START. All filters default off (capture  */
/* everything). See clst_set_filter().                                      */
/* ====================================================================== */
#define CLST_OFF_GLOBAL_FILT_CTRL  (CLST_GLOBAL_BASE + 0x18u) /* RW: [0] addr_en, [1] noise_en */
#define CLST_OFF_GLOBAL_FILT_START (CLST_GLOBAL_BASE + 0x20u) /* RW: [51:0] 64B-aligned byte addr */
#define CLST_OFF_GLOBAL_FILT_LEN   (CLST_GLOBAL_BASE + 0x28u) /* RW: [31:0] window length in cache lines */

#define CLST_FILT_CTRL_ADDR_EN     (1u << 0) /* capture only beats in [start, start+len*64) */
#define CLST_FILT_CTRL_NOISE_EN    (1u << 1) /* drop beats with ip_orig==ip_final==Invalid */

/* STATUS bit layout. */
#define CLST_STATUS_STATE_MASK     0x7u
#define CLST_STATUS_BEAT_VALID_BIT 8
#define CLST_STATUS_SEQ_SHIFT      32

/* FSM state encoding (STATUS[2:0]). */
typedef enum {
    CLST_FSM_IDLE     = 0,
    CLST_FSM_RUNNING  = 1,
    CLST_FSM_OVERFLOW = 2,
    CLST_FSM_ERROR    = 3,
} clst_fsm_state_t;

/* ====================================================================== */
/* Cache-coherence info encoded in tdata[71:52]                           */
/* ====================================================================== */
typedef enum {
    CLST_STATE_INVALID         = 0x0,
    CLST_STATE_SHARED          = 0x1,
    CLST_STATE_EXCLUSIVE       = 0x2,
    CLST_STATE_MODIFIED        = 0x3,
    CLST_STATE_IMPRECISE_IS    = 0x4,
    CLST_STATE_IMPRECISE_IM    = 0x5,
    CLST_STATE_IMPRECISE_EM    = 0x6,
    CLST_STATE_UNKNOWN         = 0x7,
} clst_cache_state_t;

typedef enum {
    CLST_SRC_CAFU = 0,
    CLST_SRC_HOST = 1,
} clst_change_source_t;

/* ====================================================================== */
/* Decoded frame                                                          */
/* ====================================================================== */
typedef struct {
    uint8_t  channel_id;          /* 0..3, see host_guide.md §3.1 */
    uint32_t beat_seq;            /* device-side seq# of this beat */
    uint32_t ringbuf_occupancy;   /* DBG_RB[10:0] at consume time */

    /* st_clk cycles elapsed since the most recent global START/RESET.
     * Wraps every 2^48 cycles; shared across all 4 channels so values
     * are directly comparable when reordering beats globally. */
    uint64_t timestamp;

    /* Raw 72-bit tdata reassembled from TDATA_LO/HI. */
    unsigned __int128 raw_tdata;

    /* Address: tdata[51:0] is the cache-line index. */
    uint64_t cl_addr;             /* tdata[51:0] */
    uint64_t byte_addr;           /* cl_addr << 6 */

    /* Coherence info (tdata[71:52]). */
    uint32_t raw_coh_info;
    clst_cache_state_t   ip_orig;
    clst_cache_state_t   ip_final;
    clst_cache_state_t   host_orig;
    clst_cache_state_t   host_final;
    clst_change_source_t source;

    /* AXI-ST sidebands. */
    uint16_t tstrb;
    uint8_t  tdest;
    uint16_t tkeep;
    uint8_t  tlast;
    uint8_t  tid;
    uint8_t  tuser;
} clst_frame_t;

/* ====================================================================== */
/* Frame buffer                                                           */
/* ====================================================================== */
/*
 * Beats are drained channel-by-channel in round-robin order, so the order
 * they come off the bus is NOT their global capture order. To log beats in
 * capture order, process_channel() appends each qualifying frame here; the
 * owner flushes the buffer (sort + print) at a phase boundary.
 *
 * Sort key is (timestamp ASC, channel_id ASC, beat_seq ASC): the shared
 * st_clk timestamp gives the cross-channel order, channel_id then beat_seq
 * break ties deterministically.
 *
 * NOTE: timestamp is the 48-bit shared cycle counter, which wraps every
 * 2^48 st_clk cycles (~8 days at 400 MHz). The sort is exact only within one
 * wrap window; in practice a capture never runs long enough to wrap, so the
 * cross-channel ordering is always exact.
 */
typedef struct {
    clst_frame_t *frames;
    size_t        count;
    size_t        cap;
} clst_frame_buf_t;

void clst_frame_buf_init(clst_frame_buf_t *b);
/* Append a copy of *f. Returns 0 on success, -1 on alloc failure. */
int  clst_frame_buf_push(clst_frame_buf_t *b, const clst_frame_t *f);
/* Sort buffered frames into capture order, print_frame() each to `out`
 * (NULL -> stdout), then reset the buffer to empty (storage is retained). */
void clst_frame_buf_flush(clst_frame_buf_t *b, FILE *out);
void clst_frame_buf_free(clst_frame_buf_t *b);

/* ====================================================================== */
/* API                                                                    */
/* ====================================================================== */

/* Reassemble + decode one beat from the three raw 64-bit register reads. */
void parse_clst_data(int channel_idx,
                     uint64_t tdata_lo, uint64_t tdata_hi, uint64_t dbq_data,
                     clst_frame_t *out);

/* Pretty-print a frame to `out_stream` (NULL -> stdout). */
void print_frame(FILE *out_stream, clst_frame_t *f);

/*
 * Drain at most one beat from `channel`. Returns:
 *    1  beat captured (appended to `buf`)
 *    0  no beat available right now (beat_valid==0 or seq unchanged)
 *   -1  MMIO error
 *
 * Address / noise filtering is done in hardware at push time (see
 * clst_set_filter), so every beat handed back here is already in-window;
 * this routine only skips AXI-ST null beats (tkeep==0). Qualifying frames
 * are pushed into `buf` (NULL -> not buffered, just snoop-counted) rather
 * than printed inline, so the owner can flush them in capture order.
 */
int process_channel(struct avmm_mem *mem, int channel,
                    clst_frame_buf_t *buf);

/*
 * Bring all 4 channels online (enable!=0: global RESET then global START)
 * or offline (enable==0: global STOP). RESET zeros beat_seq and the shared
 * timer on the device side; this routine also zeros the host's per-channel
 * last_seq and snoop counters.
 */
/* Returns 0, or -1 when an MMIO write did not go through -- which is not a
 * theoretical case: @mem opened READ-ONLY (avmm_mem_open's last argument)
 * makes every write here return -EPERM, and the monitor then reports a
 * complete set of zeros that reads exactly like "no snoops".  That is the
 * failure this whole investigation was opened on, so the caller must check
 * the return and void its CLST columns rather than publish those zeros
 * (measured 2026-08-26: 12 of 12 cells re-armed through a read-only handle,
 * device_cached_not_tracked section 13). */
int clst_monitor_enable(struct avmm_mem *mem, int enable);

/* Global broadcast helpers. Each issues a single 64-bit MMIO write that
 * fans out to all 4 channels in lockstep, so channels start/stop on the
 * same st_clk edge and the shared timer stays aligned.
 *
 * clst_global_reset() additionally zeros the host-side last_seq[] /
 * snoop_count[] mirrors, just like clst_monitor_enable(mem, 1) does. */
int clst_global_start(struct avmm_mem *mem);
int clst_global_stop (struct avmm_mem *mem);
int clst_global_reset(struct avmm_mem *mem);

/* Read the live shared cycle counter (CSR-domain snapshot, ~2 st_clk
 * cycles stale). Returns 0 and leaves *out untouched on MMIO failure. */
int clst_global_read_timer(struct avmm_mem *mem, uint64_t *out);

/*
 * Program the global hardware ingress filter (shared by all 4 channels).
 * Call before clst_global_start() / clst_monitor_enable(mem, 1).
 *
 *   addr_en         nonzero -> capture only beats whose 64 B-aligned byte
 *                   address is in [start_byte, start_byte + num_cachelines*64).
 *   noise_en        nonzero -> drop beats where the IP cache was uninvolved
 *                   (ip_orig == ip_final == Invalid), which also covers the
 *                   all-zero null beats.
 *   start_byte      window start, a physical/byte address (low 6 bits ignored).
 *   num_cachelines  window length in cache lines.
 *
 * Writes START then LEN then CTRL (enables applied last). Returns 0 on
 * success, -1 on the first MMIO write failure.
 */
int clst_set_filter(struct avmm_mem *mem, int addr_en, int noise_en,
                    uint64_t start_byte, uint32_t num_cachelines);

/* Name of the AXI-ST source feeding `channel` (e.g. "axistd0"). */
const char *clst_channel_name(int channel);

/* ====================================================================== */
/* H2D CLST event counter for filtered host requests hitting DCOH)          */
/* ====================================================================== */

/*
 * Returns nonzero if @f is a host-sourced CLST frame for a line that
 * DCOH held in a precise valid state. The counted signature is:
 *     - Source        = Host request
 *     - IP $ Original = M, E, or S        (the device was caching the line)
 *
 * IP $ Final may either downgrade (for invalidations / ownership changes)
 * or remain at the same valid state. The latter matters for HDM reads such
 * as Shared -> Shared, which are still host-to-device CLST events for the
 * target line. Numerical encoding is I=0 < S=1 < E=2 < M=3; Imprecise
 * codes (>=4) are skipped on the IP side.
 *
 * The running counters are applied after the HW ingress filter, so
 * clst_get_snoop_count*() matches the same filtered beat stream printed
 * to the per-beat log.
 */
int clst_frame_is_snoop_to_device(const clst_frame_t *f);

/* Cumulative count of qualifying snoop frames observed since the last
 * call to clst_monitor_enable(mem, 1) (which resets the counters
 * alongside the device-side ring buffer). */
uint64_t clst_get_snoop_count(int channel);

/* Same, summed across all 4 channels. */
uint64_t clst_get_snoop_count_total(void);

#endif /* __CLST_MONITOR_HOST_H__ */
