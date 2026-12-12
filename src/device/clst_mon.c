/**
 * File: src/device/clst_mon.c
 * Author: Peichen Guo
 * Description:
 *   Threaded wrapper around clst_monitor_host.c. Owns the BAR2 mapping
 *   for the lifetime of one monitor session, runs a poll thread that
 *   drains all 4 AXI-ST channels via process_channel(), and exposes
 *   atomic counter snapshots to the creator.
 *
 *   See include/clst_mon.h for the public API.
 */

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "device/avmm.h"
#include "device/clst_mon.h"
#include "device/clst_monitor_host.h"
#include "device/clst_trace.h"
#include "device/hdm_monitor.h"
#include "device/traffic_generator.h"
#include "platform/plat_log.h"

struct clst_mon {
    /* Configuration snapshot — owned copies of caller-supplied data.
     * beat_log is the destination for the NEXT buffer flush; the creator
     * hot-swaps it (see clst_mon_set_beat_log) under buf_lock. */
    uint64_t filter_addr;
    uint64_t filter_size;
    int      filter_noise;
    _Atomic(FILE *) beat_log;

    /* MMIO + poll thread. */
    struct avmm_mem mem;
    int             mem_open;
    pthread_t       thr;
    int             thr_started;
    _Atomic int     stop;

    /* Capture-order frame buffer, flushed sorted to beat_log. Shared
     * between the poll thread and clst_mon_set_beat_log; guard with
     * buf_lock. */
    clst_frame_buf_t buf;
    pthread_mutex_t  buf_lock;

    /* Unified event trace (opt-in via cfg->trace). When enabled, the poll
     * thread also drains the HDM (0x300) and TGEN-trace (0x2C8) mirror
     * frames and mirrors every real CLST beat into one timestamp-mergeable
     * buffer, dumped sorted by clst_mon_dump_trace(). Guarded by buf_lock
     * alongside `buf`. See doc/specs/done/2026-06-26-unified-event-trace-host.md. */
    int          trace_enabled;
    uint32_t     hdm_last_seq;
    uint32_t     tgen_last_seq;
    trace_evt_t *trace_evts;
    size_t       trace_count;
    size_t       trace_cap;

    _Atomic uint64_t cnt_total_frames;
    _Atomic uint64_t cnt_host_events;
    _Atomic uint64_t cnt_host_s_to_i;
    _Atomic uint64_t cnt_host_valid_to_i;
    _Atomic uint64_t cnt_host_valid_any;
    _Atomic uint64_t cnt_dev_events;
    _Atomic uint64_t cnt_dev_i_to_s;
    _Atomic uint64_t cnt_dev_valid_to_i;
    _Atomic uint64_t cnt_imprecise_ip;
};

/* ====================================================================== */
/* Unified event trace (opt-in)                                           */
/*                                                                        */
/* The HDM and TGEN-trace frames mirror a CLST channel's wire protocol    */
/* (STATUS beat_valid=bit8 / seq=[63:32], pop via BEAT_DONE), so the      */
/* drains below are CLST's process_channel() reduced to those two frames. */
/* All three sources share the 48-bit timer, so the merge is one qsort.   */
/* ====================================================================== */

static int trace_push(clst_mon_t *m, const trace_evt_t *ev)
{
    if (m->trace_count == m->trace_cap) {
        size_t ncap = m->trace_cap ? m->trace_cap * 2 : 256;
        trace_evt_t *n = realloc(m->trace_evts, ncap * sizeof(*n));
        if (!n) {
            static int warned = 0;   /* one monitor per process */
            if (!warned) {
                warned = 1;
                fprintf(stderr, "[clst_mon] trace buffer realloc failed; "
                                "dropping further trace events\n");
            }
            return -1;
        }
        m->trace_evts = n;
        m->trace_cap  = ncap;
    }
    m->trace_evts[m->trace_count++] = *ev;
    return 0;
}

/* One decoded CLST beat -> unified record (aux packs the coherence states). */
static void clst_frame_to_trace(const clst_frame_t *f, trace_evt_t *ev)
{
    ev->ts     = f->timestamp;
    ev->source = TRC_CLST;
    ev->sub    = f->channel_id;                   /* 0=d0 1=d1 2=h0 3=h1 */
    ev->dir    = 0;
    ev->addr   = f->cl_addr;
    ev->op_id  = 0;
    ev->aux    = ((uint32_t)(f->ip_orig    & 0xF))
               | ((uint32_t)(f->ip_final   & 0xF) << 4)
               | ((uint32_t)(f->host_orig  & 0xF) << 8)
               | ((uint32_t)(f->host_final & 0xF) << 12)
               | ((uint32_t)(f->source     & 0x1) << 16);
    ev->seq    = f->beat_seq;
}

/* Drain all available HDM-AXI beats (0x300 frame). Returns #drained, -1 err. */
static int hdm_drain(clst_mon_t *m)
{
    int n = 0;
    for (;;) {
        uint64_t status;
        if (avmm_mem_read64(&m->mem, HDM_BASE + HDM_OFF_STATUS, &status) != 0)
            return -1;
        if (!(status & (1ULL << CLST_STATUS_BEAT_VALID_BIT))) break;
        uint32_t seq = (uint32_t)(status >> CLST_STATUS_SEQ_SHIFT);
        if (seq == m->hdm_last_seq) break;       /* device hasn't latched next */

        uint64_t lo, hi;
        if (avmm_mem_read64(&m->mem, HDM_BASE + HDM_OFF_DATA_LO, &lo) != 0 ||
            avmm_mem_read64(&m->mem, HDM_BASE + HDM_OFF_DATA_HI, &hi) != 0)
            return -1;
        m->hdm_last_seq = seq;
        if (avmm_mem_write64(&m->mem, HDM_BASE + HDM_OFF_BEAT_DONE, 1ull) != 0)
            fprintf(stderr, "[clst_mon] HDM BEAT_DONE write failed\n");

        hdm_evt_t h;
        hdm_decode(lo, hi, &h);
        trace_evt_t ev = {0};
        ev.ts     = h.ts;
        ev.source = TRC_HDM;
        ev.sub    = h.phase;
        ev.dir    = (h.phase == HDM_PH_AW || h.phase == HDM_PH_B) ? 1 : 0;
        ev.addr   = h.addr;
        ev.op_id  = h.id;
        ev.aux    = (uint32_t)h.resp | ((uint32_t)h.wpartial << 2);
        ev.seq    = seq;
        trace_push(m, &ev);
        n++;
    }
    return n;
}

/* Drain all available TGEN self-report beats (0x2C8 frame). */
static int tgen_trace_drain(clst_mon_t *m)
{
    int n = 0;
    for (;;) {
        uint64_t status;
        if (avmm_mem_read64(&m->mem, TGEN_TRACE_STATUS, &status) != 0)
            return -1;
        if (!(status & (1ULL << CLST_STATUS_BEAT_VALID_BIT))) break;
        uint32_t seq = (uint32_t)(status >> CLST_STATUS_SEQ_SHIFT);
        if (seq == m->tgen_last_seq) break;

        uint64_t lo, hi;
        if (avmm_mem_read64(&m->mem, TGEN_TRACE_DATA_LO, &lo) != 0 ||
            avmm_mem_read64(&m->mem, TGEN_TRACE_DATA_HI, &hi) != 0)
            return -1;
        m->tgen_last_seq = seq;
        if (avmm_mem_write64(&m->mem, TGEN_TRACE_BEAT_DONE, 1ull) != 0)
            fprintf(stderr, "[clst_mon] TGEN trace BEAT_DONE write failed\n");

        tgen_evt_t t;
        tgen_trace_decode(lo, hi, &t);
        trace_evt_t ev = {0};
        ev.ts     = t.ts;
        ev.source = TRC_TGEN;
        ev.sub    = t.kind;
        ev.dir    = t.dir;
        ev.addr   = t.addr;
        ev.op_id  = t.op_id;
        ev.aux    = (uint32_t)t.cache_hint
                  | ((uint32_t)t.target_hdm << 4)
                  | ((uint32_t)t.d2h_bypass << 5)
                  | ((uint32_t)t.resp << 6);
        ev.seq    = seq;
        trace_push(m, &ev);
        n++;
    }
    return n;
}

static int clst_state_is_precise_valid(clst_cache_state_t s)
{
    return s >= CLST_STATE_SHARED && s <= CLST_STATE_MODIFIED;
}

static void clst_mon_count_frame(clst_mon_t *m, const clst_frame_t *f)
{
    if (!m || !f) return;

    atomic_fetch_add_explicit(&m->cnt_total_frames, 1, memory_order_relaxed);

    if (f->ip_orig > CLST_STATE_MODIFIED ||
        f->ip_final > CLST_STATE_MODIFIED) {
        atomic_fetch_add_explicit(&m->cnt_imprecise_ip, 1,
                                  memory_order_relaxed);
    }

    if (f->source == CLST_SRC_HOST) {
        atomic_fetch_add_explicit(&m->cnt_host_events, 1,
                                  memory_order_relaxed);
        if (f->ip_orig == CLST_STATE_SHARED &&
            f->ip_final == CLST_STATE_INVALID) {
            atomic_fetch_add_explicit(&m->cnt_host_s_to_i, 1,
                                      memory_order_relaxed);
        }
        if (clst_state_is_precise_valid(f->ip_orig)) {
            atomic_fetch_add_explicit(&m->cnt_host_valid_any, 1,
                                      memory_order_relaxed);
            if (f->ip_final == CLST_STATE_INVALID) {
                atomic_fetch_add_explicit(&m->cnt_host_valid_to_i, 1,
                                          memory_order_relaxed);
            }
        }
    } else {
        atomic_fetch_add_explicit(&m->cnt_dev_events, 1, memory_order_relaxed);
        if (f->ip_orig == CLST_STATE_INVALID &&
            f->ip_final == CLST_STATE_SHARED) {
            atomic_fetch_add_explicit(&m->cnt_dev_i_to_s, 1,
                                      memory_order_relaxed);
        }
        if (clst_state_is_precise_valid(f->ip_orig) &&
            f->ip_final == CLST_STATE_INVALID) {
            atomic_fetch_add_explicit(&m->cnt_dev_valid_to_i, 1,
                                      memory_order_relaxed);
        }
    }
}

static void *poll_thread(void *arg)
{
    clst_mon_t *m = (clst_mon_t *)arg;
    while (!atomic_load_explicit(&m->stop, memory_order_acquire)) {
        int any = 0;
        pthread_mutex_lock(&m->buf_lock);
        for (int ch = 0; ch < CLST_MON_NUM_CHANNELS; ch++) {
            size_t before = m->buf.count;
            int r = process_channel(&m->mem, ch, &m->buf);
            if (r > 0) {
                any = 1;
                /* Mirror every real CLST beat into the unified trace. A null
                 * beat (tkeep==0) returns 1 WITHOUT appending, so key off the
                 * buffer growing, not the return code. */
                if (m->buf.count > before) {
                    const clst_frame_t *f = &m->buf.frames[m->buf.count - 1];
                    clst_mon_count_frame(m, f);
                    if (m->trace_enabled) {
                        trace_evt_t ev;
                        clst_frame_to_trace(f, &ev);
                        trace_push(m, &ev);
                    }
                }
            } else if (r < 0) {
                /* MMIO error — surface and stop polling. */
                pthread_mutex_unlock(&m->buf_lock);
                fprintf(stderr, "[clst_mon] process_channel(ch=%d) error\n", ch);
                return NULL;
            }
        }
        if (m->trace_enabled) {
            int h = hdm_drain(m);
            int t = tgen_trace_drain(m);
            if (h > 0 || t > 0) any = 1;
            if (h < 0 || t < 0) {
                /* Trace-frame MMIO failure: drop the trace but keep CLST
                 * monitoring alive (don't kill the whole poll thread). */
                fprintf(stderr, "[clst_mon] trace frame drain error; "
                                "disabling unified trace\n");
                m->trace_enabled = 0;
            }
        }
        pthread_mutex_unlock(&m->buf_lock);
        /* Idle backoff matches the standalone monitor's 10us. Short
         * enough to keep up with bursty beats, long enough to not pin
         * a CPU at 100% during quiet windows. */
        if (!any) usleep(10);
    }
    return NULL;
}

clst_mon_t *clst_mon_start(const clst_mon_cfg_t *cfg)
{
    if (!cfg || !cfg->bdf) { errno = EINVAL; return NULL; }

    clst_mon_t *m = calloc(1, sizeof(*m));
    if (!m) { errno = ENOMEM; return NULL; }
    m->filter_addr   = cfg->filter_addr;
    m->filter_size   = cfg->filter_size;
    m->filter_noise  = cfg->filter_noise;
    m->trace_enabled = cfg->trace;   /* trace buffers zero-init'd by calloc */
    atomic_store_explicit(&m->beat_log, cfg->beat_log, memory_order_relaxed);
    atomic_store(&m->stop, 0);
    clst_frame_buf_init(&m->buf);
    pthread_mutex_init(&m->buf_lock, NULL);

    if (avmm_mem_open(&m->mem, cfg->bdf, 2, 1) != 0) {
        pthread_mutex_destroy(&m->buf_lock);
        free(m);
        return NULL;
    }
    m->mem_open = 1;

    /* Program the HW ingress filter before START so noise / out-of-range
     * beats are dropped before they consume ring-buffer space. With the HW
     * filter live, process_channel does no address filtering of its own. */
    {
        uint32_t filt_cls = (uint32_t)((m->filter_size + 63) / 64);
        int      addr_en  = (m->filter_size > 0);
        if (clst_set_filter(&m->mem, addr_en, m->filter_noise,
                            m->filter_addr, filt_cls) != 0)
            fprintf(stderr, "[clst_mon] HW filter programming failed; "
                            "capture will be unfiltered\n");
    }

    /* Optional HDM address-range filter — program before START (config is
     * quasi-static). The window is HDM device-offset space, NOT the CXL PA
     * (see include/hdm_monitor.h). Only meaningful with trace enabled. */
    if (cfg->trace && cfg->hdm_filter) {
        avmm_mem_write64(&m->mem, HDM_BASE + HDM_OFF_FILT_START,
                         cfg->hdm_filter_addr & 0x000FFFFFFFFFFFFFULL);
        avmm_mem_write64(&m->mem, HDM_BASE + HDM_OFF_FILT_LEN,
                         (uint64_t)cfg->hdm_filter_lines);
        avmm_mem_write64(&m->mem, HDM_BASE + HDM_OFF_FILT_CTRL,
                         HDM_FILT_CTRL_ADDR_EN);
    }

    /* RESET + START all channels; zeros snoop counters too. */
    clst_monitor_enable(&m->mem, 1);

    if (pthread_create(&m->thr, NULL, poll_thread, m) != 0) {
        clst_monitor_enable(&m->mem, 0);
        avmm_mem_close(&m->mem);
        clst_frame_buf_free(&m->buf);
        pthread_mutex_destroy(&m->buf_lock);
        free(m);
        return NULL;
    }
    m->thr_started = 1;
    return m;
}

uint64_t clst_mon_snoops(clst_mon_t *m)
{
    if (!m) return 0;
    return clst_get_snoop_count_total();
}

void clst_mon_snoops_per_channel(clst_mon_t *m,
                                 uint64_t out[CLST_MON_NUM_CHANNELS])
{
    if (!out) return;
    for (int ch = 0; ch < CLST_MON_NUM_CHANNELS; ch++)
        out[ch] = m ? clst_get_snoop_count(ch) : 0;
}

void clst_mon_counts(clst_mon_t *m, clst_mon_counts_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!m) return;
    out->total_frames =
        atomic_load_explicit(&m->cnt_total_frames, memory_order_relaxed);
    out->host_events =
        atomic_load_explicit(&m->cnt_host_events, memory_order_relaxed);
    out->host_s_to_i =
        atomic_load_explicit(&m->cnt_host_s_to_i, memory_order_relaxed);
    out->host_valid_to_i =
        atomic_load_explicit(&m->cnt_host_valid_to_i, memory_order_relaxed);
    out->host_valid_any =
        atomic_load_explicit(&m->cnt_host_valid_any, memory_order_relaxed);
    out->dev_events =
        atomic_load_explicit(&m->cnt_dev_events, memory_order_relaxed);
    out->dev_i_to_s =
        atomic_load_explicit(&m->cnt_dev_i_to_s, memory_order_relaxed);
    out->dev_valid_to_i =
        atomic_load_explicit(&m->cnt_dev_valid_to_i, memory_order_relaxed);
    out->imprecise_ip =
        atomic_load_explicit(&m->cnt_imprecise_ip, memory_order_relaxed);
}

void clst_mon_set_beat_log(clst_mon_t *m, FILE *new_log)
{
    if (!m) return;
    /* Flush everything captured so far to the OLD log (in capture order)
     * before redirecting, so test-phase beats stay in the test file and
     * only beats drained after this point land in the new file. */
    pthread_mutex_lock(&m->buf_lock);
    FILE *old_log = atomic_load_explicit(&m->beat_log, memory_order_relaxed);
    if (old_log)
        clst_frame_buf_flush(&m->buf, old_log);
    else
        m->buf.count = 0;
    m->beat_log = new_log;
    pthread_mutex_unlock(&m->buf_lock);
}

/* ---- Unified trace dump -------------------------------------------------- */

static const char *trc_src_name(trc_src_t s)
{
    switch (s) {
        case TRC_CLST: return "CLST";
        case TRC_HDM:  return "HDM";
        case TRC_TGEN: return "TGEN";
        default:       return "?";
    }
}

static const char *clst_state_short(unsigned s)
{
    static const char *const n[8] = { "I","S","E","M","iIS","iIM","iEM","?" };
    return n[s & 0x7];
}

static const char *hdm_phase_short(unsigned p)
{
    static const char *const n[4] = { "AR","R","AW","B" };
    return n[p & 0x3];
}

/* Render the source-specific 'detail' column (no commas — CSV-safe). */
static void trace_detail(const trace_evt_t *e, char *buf, size_t n)
{
    switch (e->source) {
    case TRC_CLST: {
        unsigned ipo = e->aux & 0xF, ipf = (e->aux >> 4) & 0xF;
        unsigned ho  = (e->aux >> 8) & 0xF, hf = (e->aux >> 12) & 0xF;
        unsigned src = (e->aux >> 16) & 0x1;
        snprintf(buf, n, "ip=%s->%s host=%s->%s src=%s",
                 clst_state_short(ipo), clst_state_short(ipf),
                 clst_state_short(ho),  clst_state_short(hf),
                 src ? "host" : "dev");
        break;
    }
    case TRC_HDM: {
        unsigned resp = e->aux & 0x3, wp = (e->aux >> 2) & 0x1;
        if (e->sub == HDM_PH_R || e->sub == HDM_PH_B)
            snprintf(buf, n, "%s resp=%u", hdm_phase_short(e->sub), resp);
        else if (e->sub == HDM_PH_AW)
            snprintf(buf, n, "AW wpartial=%u", wp);
        else
            snprintf(buf, n, "%s", hdm_phase_short(e->sub));
        break;
    }
    case TRC_TGEN: {
        unsigned hint = e->aux & 0xF, tgt = (e->aux >> 4) & 0x1;
        unsigned byp = (e->aux >> 5) & 0x1, resp = (e->aux >> 6) & 0x3;
        if (e->sub == TGEN_EV_ISSUE)
            snprintf(buf, n, "issue dir=%c hint=0x%x target_hdm=%u bypass=%u",
                     e->dir ? 'W' : 'R', hint, tgt, byp);
        else
            snprintf(buf, n, "complete dir=%c resp=%u", e->dir ? 'W' : 'R', resp);
        break;
    }
    default:
        snprintf(buf, n, "?");
    }
}

int clst_mon_dump_trace(clst_mon_t *m, const char *path)
{
    if (!m || !path) return -1;

    /* Sort + snapshot a PRIVATE copy under the lock, then release it before
     * the file I/O. Holding buf_lock across the whole formatted write would
     * stall the poll thread for the dump's duration and could overflow the
     * FPGA rings (silent beat drops); the snapshot keeps draining alive. */
    pthread_mutex_lock(&m->buf_lock);
    size_t n = m->trace_count;
    trace_evt_t *snap = n ? malloc(n * sizeof(*snap)) : NULL;
    if (n && !snap) { pthread_mutex_unlock(&m->buf_lock); return -1; }
    if (n) {
        qsort(m->trace_evts, n, sizeof(m->trace_evts[0]), trace_evt_cmp);
        memcpy(snap, m->trace_evts, n * sizeof(*snap));
    }
    pthread_mutex_unlock(&m->buf_lock);

    FILE *f = fopen(path, "w");
    if (!f) { free(snap); return -1; }
    fprintf(f, "ts_cycles,ts_ns,source,sub,dir,addr,detail,seq,id\n");
    for (size_t i = 0; i < n; i++) {
        const trace_evt_t *e = &snap[i];
        char detail[160];
        trace_detail(e, detail, sizeof detail);
        fprintf(f, "%llu,%.1f,%s,%u,%u,0x%llx,%s,%u,%u\n",
                (unsigned long long)e->ts,
                (double)e->ts / 0.4,            /* 0.4 GHz -> ns */
                trc_src_name(e->source),
                (unsigned)e->sub, (unsigned)e->dir,
                (unsigned long long)e->addr, detail,
                (unsigned)e->seq, (unsigned)e->op_id);
    }
    fclose(f);
    free(snap);
    fprintf(stderr, "[clst_mon] wrote %zu trace events to %s\n", n, path);
    return 0;
}

int clst_mon_stop(clst_mon_t *m)
{
    if (!m) return 0;
    if (m->thr_started) {
        atomic_store_explicit(&m->stop, 1, memory_order_release);
        pthread_join(m->thr, NULL);
        m->thr_started = 0;
    }
    if (m->mem_open) {
        /* Poll thread is joined, so the buffer is ours without the lock.
         * STOP, then drain anything the hardware latched between the stop
         * flag and the thread exit. */
        clst_monitor_enable(&m->mem, 0);
        for (int i = 0; i < 64; i++) {
            int any = 0;
            for (int ch = 0; ch < CLST_MON_NUM_CHANNELS; ch++) {
                size_t before = m->buf.count;
                int r = process_channel(&m->mem, ch, &m->buf);
                if (r > 0) {
                    any = 1;
                    if (m->buf.count > before)
                        clst_mon_count_frame(m, &m->buf.frames[m->buf.count - 1]);
                }
            }
            if (!any) break;
        }
        FILE *log = atomic_load_explicit(&m->beat_log, memory_order_relaxed);
        if (log)
            clst_frame_buf_flush(&m->buf, log);
        else
            m->buf.count = 0;
        avmm_mem_close(&m->mem);
        m->mem_open = 0;
    }
    clst_frame_buf_free(&m->buf);
    free(m->trace_evts);
    pthread_mutex_destroy(&m->buf_lock);
    free(m);
    return 0;
}
