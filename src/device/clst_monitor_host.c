/**
 * File: src/device/clst_monitor_host.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-05-20
 * Description:
 *   Host driver for the CLST monitor. Matches the per-channel 64-bit
 *   register map in fpga/cxl_monitor/.../traffic_monitor/clst_monitor.sv
 *   (see doc/host_guide.md §3).
 *
 *   Per-beat handshake (per channel):
 *     1. Read STATUS, check beat_valid=1 AND beat_seq != last_seq.
 *     2. Read TDATA_LO, TDATA_HI, DBQ_DATA.
 *     3. Commit last_seq = beat_seq, then write 1 to BEAT_DONE.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <errno.h>

#include "device/clst_monitor_host.h"

/* ====================================================================== */
/* Per-channel host-side state                                            */
/* ====================================================================== */

/* Last beat_seq the host has already consumed on each channel.
 * Initialized to 0 (the device's post-RESET value), and zeroed again by
 * clst_monitor_enable(1) whenever channels are RESET. */
static uint32_t last_seq[CLST_NUM_CHANNELS];

/* Per-channel running counter of host->device CLST events (see
 * clst_frame_is_snoop_to_device() for the qualifying signature).
 * Zeroed alongside last_seq[] whenever the channels are RESET via
 * clst_monitor_enable(mem, 1).
 *
 * Updated by the clst_mon poll thread, read by the main thread between
 * repeats; declared atomic so per-snapshot deltas are well-defined
 * without a heavier lock. Relaxed ordering is enough: snoop counts are
 * just statistics, not control flow. */
static _Atomic uint64_t snoop_count[CLST_NUM_CHANNELS];

static const char *channel_names[CLST_NUM_CHANNELS] = {
    "axistd0", "axistd1", "axisth0", "axisth1"
};

const char *clst_channel_name(int channel)
{
    if (channel < 0 || channel >= CLST_NUM_CHANNELS) return "?";
    return channel_names[channel];
}

/* ====================================================================== */
/* Enum stringifiers                                                      */
/* ====================================================================== */

const char *get_state_str(clst_cache_state_t s)
{
    switch (s) {
        case CLST_STATE_INVALID:      return "Invalid";
        case CLST_STATE_SHARED:       return "Shared";
        case CLST_STATE_EXCLUSIVE:    return "Exclusive";
        case CLST_STATE_MODIFIED:     return "Modified";
        case CLST_STATE_IMPRECISE_IS: return "Imprecise (I/S)";
        case CLST_STATE_IMPRECISE_IM: return "Imprecise (I/M)";
        case CLST_STATE_IMPRECISE_EM: return "Imprecise (E/M)";
        case CLST_STATE_UNKNOWN:      return "Unknown";
        default:                      return "Reserved";
    }
}

const char *get_source_str(clst_change_source_t src)
{
    return (src == CLST_SRC_HOST) ? "Host request" : "CAFU request";
}

/* ====================================================================== */
/* Parse / print                                                          */
/* ====================================================================== */

void parse_clst_data(int channel_idx,
                     uint64_t tdata_lo, uint64_t tdata_hi, uint64_t dbq_data,
                     clst_frame_t *out)
{
    out->channel_id = (uint8_t)channel_idx;

    /* Reassemble 72-bit raw tdata. */
    uint8_t tdata_hi_8 = (uint8_t)(tdata_hi & 0xFFu);
    out->raw_tdata =
        ((unsigned __int128)tdata_hi_8 << 64) | (unsigned __int128)tdata_lo;

    /* TDATA_HI[63:16] carries the 48-bit shared-timer timestamp. */
    out->timestamp = (tdata_hi >> 16) & 0xFFFFFFFFFFFFULL;

    /* Address: tdata[51:0] is the 52-bit byte address (already 64 B-aligned —
     * cache-line snoops; bits [5:0] are reserved-zero per observation across
     * 3126 beats). cl_addr is byte_addr >> 6. The earlier "cl_addr << 6" was
     * inflating every reported address by 64×. */
    out->byte_addr = tdata_lo & 0x000FFFFFFFFFFFFFULL;
    out->cl_addr   = out->byte_addr >> 6;

    /* Coherence info: tdata[71:52] -> 20 bits. */
    uint32_t coh_raw =
        (uint32_t)(((uint32_t)tdata_hi_8 << 12) |
                   (uint32_t)((tdata_lo >> 52) & 0xFFFu));
    out->raw_coh_info = coh_raw;
    out->ip_orig    = (clst_cache_state_t)((coh_raw >> 0)  & 0xF);
    out->ip_final   = (clst_cache_state_t)((coh_raw >> 4)  & 0xF);
    out->host_orig  = (clst_cache_state_t)((coh_raw >> 8)  & 0xF);
    out->host_final = (clst_cache_state_t)((coh_raw >> 12) & 0xF);
    out->source     = (clst_change_source_t)((coh_raw >> 16) & 0x1);

    /* DBQ sidebands. */
    uint32_t dbq0 = (uint32_t)(dbq_data & 0xFFFFFFFFu);
    uint32_t dbq1 = (uint32_t)(dbq_data >> 32);

    out->tstrb = (uint16_t)(dbq0 & 0x1FFu);
    out->tdest = (uint8_t) ((dbq0 >> 9)  & 0x7u);
    out->tkeep = (uint16_t)((dbq0 >> 12) & 0x1FFu);

    out->tlast = (uint8_t)(dbq1 & 0x1u);
    out->tid   = (uint8_t)((dbq1 >> 1) & 0xFFu);
    out->tuser = (uint8_t)((dbq1 >> 9) & 0xFFu);
}

void print_frame(FILE *out_stream, clst_frame_t *f)
{
    FILE *target = out_stream ? out_stream : stdout;

    fprintf(target,
            "================ [Ch %u %s] beat_seq=%u ================\n",
            f->channel_id, clst_channel_name(f->channel_id), f->beat_seq);
    fprintf(target, "  Timestamp    : %llu cycles\n",
            (unsigned long long)f->timestamp);
    fprintf(target, "  RB Occupancy : %u\n", f->ringbuf_occupancy);
    fprintf(target, "  Raw TData    : 0x%02x%016lx\n",
            (uint8_t)(f->raw_tdata >> 64), (uint64_t)f->raw_tdata);
    fprintf(target, "  Byte Address : 0x%016lx\n", f->byte_addr);
    fprintf(target, "  CL Address   : 0x%013lx\n", f->cl_addr);
    fprintf(target, "  Raw Coh Info : 0x%05x\n", f->raw_coh_info);
    fprintf(target, "    Source     : 0x%x (%s)\n",
            f->source, get_source_str(f->source));
    fprintf(target, "    IP Orig    : 0x%x (%s)\n",
            f->ip_orig, get_state_str(f->ip_orig));
    fprintf(target, "    IP Final   : 0x%x (%s)\n",
            f->ip_final, get_state_str(f->ip_final));
    fprintf(target, "    Host Orig  : 0x%x (%s)\n",
            f->host_orig, get_state_str(f->host_orig));
    fprintf(target, "    Host Final : 0x%x (%s)\n",
            f->host_final, get_state_str(f->host_final));
    fprintf(target, "  AXI-ST Info  :\n");
    fprintf(target, "    tstrb: 0x%03x, tkeep: 0x%03x, tdest: %u\n",
            f->tstrb, f->tkeep, f->tdest);
    fprintf(target, "    tid:   0x%02x,  tuser: 0x%02x,  tlast: %u\n",
            f->tid, f->tuser, f->tlast);
    fprintf(target, "====================================================\n\n");

    if (out_stream) fflush(out_stream);
}

/* ====================================================================== */
/* Frame buffer (capture-order log)                                       */
/* ====================================================================== */

void clst_frame_buf_init(clst_frame_buf_t *b)
{
    if (!b) return;
    b->frames = NULL;
    b->count  = 0;
    b->cap    = 0;
}

int clst_frame_buf_push(clst_frame_buf_t *b, const clst_frame_t *f)
{
    if (!b || !f) return -1;
    if (b->count == b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 256;
        clst_frame_t *n = realloc(b->frames, ncap * sizeof(*n));
        if (!n) return -1;
        b->frames = n;
        b->cap    = ncap;
    }
    b->frames[b->count++] = *f;
    return 0;
}

/* (timestamp, channel_id, beat_seq) ascending — see clst_frame_buf_t. */
static int frame_cmp(const void *pa, const void *pb)
{
    const clst_frame_t *a = pa, *b = pb;
    if (a->timestamp  != b->timestamp)  return a->timestamp  < b->timestamp  ? -1 : 1;
    if (a->channel_id != b->channel_id) return a->channel_id < b->channel_id ? -1 : 1;
    if (a->beat_seq   != b->beat_seq)   return a->beat_seq   < b->beat_seq   ? -1 : 1;
    return 0;
}

void clst_frame_buf_flush(clst_frame_buf_t *b, FILE *out)
{
    if (!b) return;
    if (b->count > 1)
        qsort(b->frames, b->count, sizeof(b->frames[0]), frame_cmp);
    for (size_t i = 0; i < b->count; i++)
        print_frame(out, &b->frames[i]);
    b->count = 0;
}

void clst_frame_buf_free(clst_frame_buf_t *b)
{
    if (!b) return;
    free(b->frames);
    b->frames = NULL;
    b->count  = 0;
    b->cap    = 0;
}

/* ====================================================================== */
/* Drain one beat from a channel                                          */
/* ====================================================================== */

int process_channel(struct avmm_mem *mem, int channel,
                    clst_frame_buf_t *buf)
{
    if (channel < 0 || channel >= CLST_NUM_CHANNELS) return -1;

    uint32_t base = CLST_CH_BASE(channel);
    uint64_t status, tdata_lo, tdata_hi, dbq_data, dbg_rb;

    if (avmm_mem_read64(mem, base + CLST_OFF_STATUS, &status) != 0)
        return -1;

    if (!(status & (1ULL << CLST_STATUS_BEAT_VALID_BIT)))
        return 0;

    uint32_t seq = (uint32_t)(status >> CLST_STATUS_SEQ_SHIFT);
    if (seq == last_seq[channel])
        return 0;       /* stale — device hasn't latched the next beat yet */

    if (avmm_mem_read64(mem, base + CLST_OFF_TDATA_LO, &tdata_lo) != 0 ||
        avmm_mem_read64(mem, base + CLST_OFF_TDATA_HI, &tdata_hi) != 0 ||
        avmm_mem_read64(mem, base + CLST_OFF_DBQ_DATA, &dbq_data) != 0 ||
        avmm_mem_read64(mem, base + CLST_OFF_DBG_RB,   &dbg_rb)   != 0) {
        return -1;
    }

    /* Mark consumed BEFORE releasing the beat; if BEAT_DONE somehow
     * fails, the seq-mismatch test still keeps us from double-processing. */
    last_seq[channel] = seq;

    if (avmm_mem_write64(mem, base + CLST_OFF_BEAT_DONE, 1ull) != 0) {
        fprintf(stderr, "process_channel(%d): BEAT_DONE write failed\n",
                channel);
    }

    clst_frame_t frame;
    parse_clst_data(channel, tdata_lo, tdata_hi, dbq_data, &frame);
    frame.beat_seq          = seq;
    frame.ringbuf_occupancy = (uint32_t)(dbg_rb & 0x7FFu);

    /* AXI-ST null beat: the IP raises tvalid with tkeep=0 to keep the
     * stream live between real CLST events. No payload bytes valid;
     * tdata decodes to all-zeros. ~92% of beats in idle measurement. */
    if (frame.tkeep == 0)
        return 1;

    /* Address / noise filtering already happened in hardware at push time
     * (see clst_set_filter), so every beat here is in-window. */
    if (clst_frame_is_snoop_to_device(&frame))
        atomic_fetch_add_explicit(&snoop_count[channel], 1,
                                  memory_order_relaxed);
    /* Buffer in capture order rather than printing here; the owner
     * sorts by (timestamp, channel) and flushes at a phase boundary. */
    clst_frame_buf_push(buf, &frame);

    return 1;
}

/* ====================================================================== */
/* Channel enable / disable                                               */
/* ====================================================================== */

/* ====================================================================== */
/* Snoop counter                                                          */
/* ====================================================================== */

int clst_frame_is_snoop_to_device(const clst_frame_t *f)
{
    if (!f) return 0;
    if (f->source != CLST_SRC_HOST) return 0;
    /* Count host-sourced CLST frames that found a precise valid DCOH
     * state. Some legal host interactions do not strictly downgrade the
     * IP state, notably host reads of HDM lines held Shared (S -> S),
     * but they are still the H2D events the matrix is trying to count.
     * Imprecise codes (>=4) should not appear on the IP side. */
    if (f->ip_orig <  CLST_STATE_SHARED   ) return 0;  /* Invalid: no copy */
    if (f->ip_orig >  CLST_STATE_MODIFIED ) return 0;  /* Imprecise/Unknown */
    return 1;
}

uint64_t clst_get_snoop_count(int channel)
{
    if (channel < 0 || channel >= CLST_NUM_CHANNELS) return 0;
    return atomic_load_explicit(&snoop_count[channel], memory_order_relaxed);
}

uint64_t clst_get_snoop_count_total(void)
{
    uint64_t t = 0;
    for (int ch = 0; ch < CLST_NUM_CHANNELS; ch++)
        t += atomic_load_explicit(&snoop_count[ch], memory_order_relaxed);
    return t;
}

/* ====================================================================== */
/* Global broadcast helpers                                               */
/* ====================================================================== */

static void clear_host_state(void)
{
    for (int ch = 0; ch < CLST_NUM_CHANNELS; ch++) {
        last_seq[ch] = 0;
        atomic_store_explicit(&snoop_count[ch], 0, memory_order_relaxed);
    }
}

int clst_global_start(struct avmm_mem *mem)
{
    return avmm_mem_write64(mem, CLST_OFF_GLOBAL_CTRL, (uint64_t)CLST_CMD_START);
}

int clst_global_stop(struct avmm_mem *mem)
{
    return avmm_mem_write64(mem, CLST_OFF_GLOBAL_CTRL, (uint64_t)CLST_CMD_STOP);
}

int clst_global_reset(struct avmm_mem *mem)
{
    int rc = avmm_mem_write64(mem, CLST_OFF_GLOBAL_CTRL, (uint64_t)CLST_CMD_RESET);
    if (rc == 0)
        clear_host_state();
    return rc;
}

int clst_global_read_timer(struct avmm_mem *mem, uint64_t *out)
{
    if (!out) return -1;
    uint64_t v = 0;
    if (avmm_mem_read64(mem, CLST_OFF_GLOBAL_TIMER, &v) != 0)
        return -1;
    *out = v & 0xFFFFFFFFFFFFULL;
    return 0;
}

int clst_set_filter(struct avmm_mem *mem, int addr_en, int noise_en,
                    uint64_t start_byte, uint32_t num_cachelines)
{
    uint64_t ctrl = 0;
    if (addr_en)  ctrl |= CLST_FILT_CTRL_ADDR_EN;
    if (noise_en) ctrl |= CLST_FILT_CTRL_NOISE_EN;

    /* Program START and LEN first, enables (CTRL) last, so the window is
     * fully defined before the filter turns on. */
    if (avmm_mem_write64(mem, CLST_OFF_GLOBAL_FILT_START,
                         start_byte & 0x000FFFFFFFFFFFFFULL) != 0)
        return -1;
    if (avmm_mem_write64(mem, CLST_OFF_GLOBAL_FILT_LEN,
                         (uint64_t)num_cachelines) != 0)
        return -1;
    if (avmm_mem_write64(mem, CLST_OFF_GLOBAL_FILT_CTRL, ctrl) != 0)
        return -1;
    return 0;
}

int clst_monitor_enable(struct avmm_mem *mem, int enable)
{
    if (enable) {
        /* RESET first (clears ringbufs, zeros beat_seq + shared timer),
         * then START. One MMIO write each — all 4 channels move together. */
        if (clst_global_reset(mem) != 0 || clst_global_start(mem) != 0) {
            fprintf(stderr, "clst_monitor_enable: global START failed\n");
            return -1;
        }
    } else {
        if (clst_global_stop(mem) != 0) {
            fprintf(stderr, "clst_monitor_enable: global STOP failed\n");
            return -1;
        }
    }
    return 0;
}
