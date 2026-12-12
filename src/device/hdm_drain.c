/**
 * File: src/device/hdm_drain.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of include/device/hdm_drain.h — the narrow, filterable
 *   drain for the two timestamped device frames.
 *
 *   The per-beat handshake is identical for both frames and identical to the
 *   one clst_mon.c uses (poll STATUS; beat_valid AND seq != last -> read
 *   DATA_LO/HI, write BEAT_DONE, decode). The decode and the trace_evt_t
 *   packing are deliberately byte-for-byte the same as clst_mon.c's, so a
 *   capture taken here and one taken there are the same records and one
 *   reducer reads both.
 */
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "device/hdm_drain.h"
#include "device/avmm.h"
#include "device/hdm_monitor.h"
#include "device/clst_monitor_host.h"
#include "device/traffic_generator.h"

#define HDM_DRAIN_DEFAULT_POLL_NS 2000u

/* Beats popped from one frame before switching to the other. Small enough that
 * a fast frame cannot monopolize the thread, large enough that the switch cost
 * (one extra STATUS read per turn) stays negligible. */
#define HDM_DRAIN_BATCH 32

/* How long hdm_drain_run_start() waits for the drain thread to park before it
 * touches the global run control. The thread parks at the top of its loop, so
 * the wait is one poll interval plus at most one beat's MMIO (~10 us); this
 * bound is three orders of magnitude above that and exists only so a wedged
 * thread cannot hang the caller forever. */
#define HDM_DRAIN_PARK_TMO_MS 200

struct hdm_drain {
    struct avmm_mem mem;
    pthread_t       thr;
    int             thr_live;
    unsigned        poll_ns;

    _Atomic int     quit;
    _Atomic int     err;
    _Atomic int     tgen_on;

    /* Park handshake. The global RESET clears both rings and the shared
     * timer; doing that while the drain thread is halfway through a pop would
     * hand it a beat assembled from a pre-reset STATUS and a post-reset
     * DATA word. `park_req` asks the thread to stop touching the BAR,
     * `parked` is its acknowledgement, and only between those two does the
     * caller drive the run control or clear the per-frame seq state. */
    _Atomic int     park_req;
    _Atomic int     parked;

    /* Drain-thread private, and only ever written by someone else while the
     * thread is parked. */
    uint32_t        hdm_last_seq;
    uint32_t        tgen_last_seq;

    /* Counters. Written by the drain thread only, read by anyone. */
    _Atomic uint64_t hdm_ar, hdm_r, hdm_aw, hdm_b;
    _Atomic uint64_t tgen_issue, tgen_done;
    _Atomic uint64_t captured, cap_lost;

    /* Capture buffer. `cap_n` is the publication point: the thread fills
     * cap[cap_n] and only then bumps cap_n, so a reader that loads cap_n
     * with acquire ordering sees a complete record. */
    trace_evt_t     *cap;
    unsigned         cap_max;
    _Atomic unsigned cap_n;
    _Atomic int      cap_armed;
};

/* ------------------------------------------------------------------ */
/* Drain thread                                                        */
/* ------------------------------------------------------------------ */

static void nap(unsigned ns)
{
    struct timespec ts = { 0, (long)ns };
    nanosleep(&ts, NULL);
}

static void drain_append(hdm_drain_t *d, const trace_evt_t *ev)
{
    if (!atomic_load_explicit(&d->cap_armed, memory_order_acquire)) return;
    unsigned n = atomic_load_explicit(&d->cap_n, memory_order_relaxed);
    if (!d->cap || n >= d->cap_max) {
        atomic_fetch_add_explicit(&d->cap_lost, 1, memory_order_relaxed);
        return;
    }
    d->cap[n] = *ev;
    atomic_store_explicit(&d->cap_n, n + 1, memory_order_release);
    atomic_fetch_add_explicit(&d->captured, 1, memory_order_relaxed);
}

/* Pop up to @budget beats from the HDM frame. Returns the number popped, or
 * -1 on an MMIO failure.
 *
 * THE BUDGET IS FAIRNESS, NOT THROTTLING. Draining a frame "until empty" is
 * only bounded if the producer is slower than the drain. The TGEN frame is
 * not: at 20 Kops/s it emits 40 K beats/s against a ~50 K beats/s drain, so an
 * unbounded inner loop kept finding one more beat and never returned. Measured
 * 2026-08-19: a solo traced cell captured 100030 TGEN beats and ZERO HDM
 * beats, because the HDM frame was never serviced at all. Alternating fixed
 * batches makes the two frames share the thread. */
static int hdm_frame_drain(hdm_drain_t *d, int budget)
{
    int n = 0;
    while (n < budget) {
        uint64_t status;
        if (avmm_mem_read64(&d->mem, HDM_BASE + HDM_OFF_STATUS, &status) != 0)
            return -1;
        if (!(status & (1ULL << CLST_STATUS_BEAT_VALID_BIT))) break;
        uint32_t seq = (uint32_t)(status >> CLST_STATUS_SEQ_SHIFT);
        if (seq == d->hdm_last_seq) break;   /* device hasn't latched next */

        uint64_t lo, hi;
        if (avmm_mem_read64(&d->mem, HDM_BASE + HDM_OFF_DATA_LO, &lo) != 0 ||
            avmm_mem_read64(&d->mem, HDM_BASE + HDM_OFF_DATA_HI, &hi) != 0)
            return -1;
        d->hdm_last_seq = seq;
        if (avmm_mem_write64(&d->mem, HDM_BASE + HDM_OFF_BEAT_DONE, 1ull) != 0)
            return -1;

        hdm_evt_t h;
        hdm_decode(lo, hi, &h);
        switch (h.phase) {
        case HDM_PH_AR: atomic_fetch_add_explicit(&d->hdm_ar, 1, memory_order_relaxed); break;
        case HDM_PH_R:  atomic_fetch_add_explicit(&d->hdm_r,  1, memory_order_relaxed); break;
        case HDM_PH_AW: atomic_fetch_add_explicit(&d->hdm_aw, 1, memory_order_relaxed); break;
        case HDM_PH_B:  atomic_fetch_add_explicit(&d->hdm_b,  1, memory_order_relaxed); break;
        default: break;
        }
        trace_evt_t ev = {0};
        ev.ts     = h.ts;
        ev.source = TRC_HDM;
        ev.sub    = h.phase;
        ev.dir    = (h.phase == HDM_PH_AW || h.phase == HDM_PH_B) ? 1 : 0;
        ev.addr   = h.addr;
        ev.op_id  = h.id;
        ev.aux    = (uint32_t)h.resp | ((uint32_t)h.wpartial << 2);
        ev.seq    = seq;
        drain_append(d, &ev);
        n++;
    }
    return n;
}

static int tgen_frame_drain(hdm_drain_t *d, int budget)
{
    int n = 0;
    while (n < budget) {
        uint64_t status;
        if (avmm_mem_read64(&d->mem, TGEN_TRACE_STATUS, &status) != 0)
            return -1;
        if (!(status & (1ULL << CLST_STATUS_BEAT_VALID_BIT))) break;
        uint32_t seq = (uint32_t)(status >> CLST_STATUS_SEQ_SHIFT);
        if (seq == d->tgen_last_seq) break;

        uint64_t lo, hi;
        if (avmm_mem_read64(&d->mem, TGEN_TRACE_DATA_LO, &lo) != 0 ||
            avmm_mem_read64(&d->mem, TGEN_TRACE_DATA_HI, &hi) != 0)
            return -1;
        d->tgen_last_seq = seq;
        if (avmm_mem_write64(&d->mem, TGEN_TRACE_BEAT_DONE, 1ull) != 0)
            return -1;

        tgen_evt_t t;
        tgen_trace_decode(lo, hi, &t);
        if (t.kind) atomic_fetch_add_explicit(&d->tgen_done,  1, memory_order_relaxed);
        else        atomic_fetch_add_explicit(&d->tgen_issue, 1, memory_order_relaxed);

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
        drain_append(d, &ev);
        n++;
    }
    return n;
}

static void *drain_fn(void *argp)
{
    hdm_drain_t *d = argp;
    for (;;) {
        if (atomic_load_explicit(&d->quit, memory_order_acquire)) break;

        if (atomic_load_explicit(&d->park_req, memory_order_acquire)) {
            atomic_store_explicit(&d->parked, 1, memory_order_release);
            nap(d->poll_ns);
            continue;
        }
        atomic_store_explicit(&d->parked, 0, memory_order_release);

        int h = hdm_frame_drain(d, HDM_DRAIN_BATCH);
        if (h < 0) { atomic_store_explicit(&d->err, 1, memory_order_release); break; }

        int t = 0;
        if (atomic_load_explicit(&d->tgen_on, memory_order_acquire)) {
            t = tgen_frame_drain(d, HDM_DRAIN_BATCH);
            if (t < 0) { atomic_store_explicit(&d->err, 1, memory_order_release); break; }
        }

        /* Back off only when BOTH frames were dry. While beats exist the loop
         * runs back to back — every nanosleep here is ring depth spent. */
        if (h == 0 && t == 0) nap(d->poll_ns);
    }
    atomic_store_explicit(&d->parked, 1, memory_order_release);
    return NULL;
}

/* Ask the drain thread to stop touching the BAR and wait for it to say so.
 * Returns 0 once parked, -1 on timeout (the caller then refuses rather than
 * driving the run control under a live reader). */
static int drain_park(hdm_drain_t *d)
{
    atomic_store_explicit(&d->park_req, 1, memory_order_release);
    for (int i = 0; i < HDM_DRAIN_PARK_TMO_MS * 10; i++) {
        if (atomic_load_explicit(&d->parked, memory_order_acquire)) return 0;
        if (atomic_load_explicit(&d->err, memory_order_acquire))    return 0;
        nap(100000u);                                   /* 100 us */
    }
    atomic_store_explicit(&d->park_req, 0, memory_order_release);
    return -1;
}

static void drain_unpark(hdm_drain_t *d)
{
    atomic_store_explicit(&d->park_req, 0, memory_order_release);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

hdm_drain_t *hdm_drain_start(const hdm_drain_cfg_t *cfg)
{
    if (!cfg || !cfg->bdf) { errno = EINVAL; return NULL; }

    hdm_drain_t *d = calloc(1, sizeof(*d));
    if (!d) { errno = ENOMEM; return NULL; }
    d->poll_ns = cfg->poll_ns ? cfg->poll_ns : HDM_DRAIN_DEFAULT_POLL_NS;

    if (cfg->cap_max) {
        d->cap = calloc(cfg->cap_max, sizeof(*d->cap));
        if (!d->cap) { free(d); errno = ENOMEM; return NULL; }
        d->cap_max = cfg->cap_max;
    }

    if (avmm_mem_open(&d->mem, cfg->bdf, 2, 1) != 0) {
        free(d->cap);
        free(d);
        return NULL;                       /* avmm_mem_open set errno */
    }

    /* Establish STOPPED rather than assume it: a previous process that died
     * mid-run leaves the timer going and the rings filling, and the first
     * hdm_drain_run_start() would then be measuring from an unknown origin.
     * Starting it is NOT done here — the caller owns that moment, because a
     * two-port TGEN launch is refused while the trace runs
     * (traffic_generator_axi.sv:270). */
    if (clst_global_stop(&d->mem) != 0) {
        avmm_mem_close(&d->mem);
        free(d->cap);
        free(d);
        errno = EIO;
        return NULL;
    }

    if (pthread_create(&d->thr, NULL, drain_fn, d) != 0) {
        avmm_mem_close(&d->mem);
        free(d->cap);
        free(d);
        errno = EAGAIN;
        return NULL;
    }
    d->thr_live = 1;
    return d;
}

int hdm_drain_stop(hdm_drain_t *d)
{
    if (!d) return 0;
    atomic_store_explicit(&d->quit, 1, memory_order_release);
    if (d->thr_live) pthread_join(d->thr, NULL);
    (void)clst_global_stop(&d->mem);
    avmm_mem_close(&d->mem);
    free(d->cap);
    free(d);
    return 0;
}

int hdm_drain_err(const hdm_drain_t *d)
{
    if (!d) return 1;
    return atomic_load_explicit(&d->err, memory_order_acquire);
}

/* ------------------------------------------------------------------ */
/* Run control / filter / capture                                      */
/* ------------------------------------------------------------------ */

int hdm_drain_run_start(hdm_drain_t *d)
{
    if (!d) return -1;
    if (drain_park(d) != 0) return -1;

    /* RESET zeroes the shared timer and flushes all three rings; START then
     * opens them on the same edge. The seq state has to be cleared in the
     * same parked window or the first beat of the new capture (seq 1) can
     * collide with a stale last_seq and be skipped. */
    int rc = 0;
    if (clst_global_reset(&d->mem) != 0) rc = -1;
    d->hdm_last_seq  = 0;
    d->tgen_last_seq = 0;
    if (rc == 0 && clst_global_start(&d->mem) != 0) rc = -1;

    drain_unpark(d);
    return rc;
}

int hdm_drain_run_stop(hdm_drain_t *d)
{
    if (!d) return -1;
    return clst_global_stop(&d->mem);
}

int hdm_drain_filter(hdm_drain_t *d, uint64_t dev_off_byte, uint32_t lines)
{
    if (!d) return -1;
    if (lines == 0)
        return avmm_mem_write64(&d->mem, HDM_BASE + HDM_OFF_FILT_CTRL, 0ull);
    if (avmm_mem_write64(&d->mem, HDM_BASE + HDM_OFF_FILT_START,
                         dev_off_byte & ~63ull) != 0 ||
        avmm_mem_write64(&d->mem, HDM_BASE + HDM_OFF_FILT_LEN,
                         (uint64_t)lines) != 0 ||
        avmm_mem_write64(&d->mem, HDM_BASE + HDM_OFF_FILT_CTRL,
                         HDM_FILT_CTRL_ADDR_EN) != 0)
        return -1;
    return 0;
}

void hdm_drain_tgen_enable(hdm_drain_t *d, int on)
{
    if (d) atomic_store_explicit(&d->tgen_on, on ? 1 : 0, memory_order_release);
}

void hdm_drain_capture_arm(hdm_drain_t *d)
{
    if (!d) return;
    atomic_store_explicit(&d->cap_armed, 0, memory_order_release);
    atomic_store_explicit(&d->cap_n, 0, memory_order_release);
    atomic_store_explicit(&d->cap_armed, 1, memory_order_release);
}

void hdm_drain_capture_disarm(hdm_drain_t *d)
{
    if (d) atomic_store_explicit(&d->cap_armed, 0, memory_order_release);
}

unsigned hdm_drain_capture_n(const hdm_drain_t *d)
{
    if (!d) return 0;
    return atomic_load_explicit(&d->cap_n, memory_order_acquire);
}

const trace_evt_t *hdm_drain_capture_buf(const hdm_drain_t *d)
{
    return d ? d->cap : NULL;
}

void hdm_drain_counts(const hdm_drain_t *d, hdm_drain_counts_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!d) return;
    out->hdm_ar     = atomic_load_explicit(&d->hdm_ar, memory_order_relaxed);
    out->hdm_r      = atomic_load_explicit(&d->hdm_r,  memory_order_relaxed);
    out->hdm_aw     = atomic_load_explicit(&d->hdm_aw, memory_order_relaxed);
    out->hdm_b      = atomic_load_explicit(&d->hdm_b,  memory_order_relaxed);
    out->tgen_issue = atomic_load_explicit(&d->tgen_issue, memory_order_relaxed);
    out->tgen_done  = atomic_load_explicit(&d->tgen_done,  memory_order_relaxed);
    out->captured   = atomic_load_explicit(&d->captured,   memory_order_relaxed);
    out->cap_lost   = atomic_load_explicit(&d->cap_lost,   memory_order_relaxed);
}

unsigned hdm_drain_capture_dump(const hdm_drain_t *d, FILE *f)
{
    if (!d || !f || !d->cap) return 0;
    unsigned n = hdm_drain_capture_n(d);
    fprintf(f, "src,phase,dir,addr_line,id,aux,ts_ticks,ts_ns\n");
    for (unsigned i = 0; i < n; i++) {
        const trace_evt_t *e = &d->cap[i];
        fprintf(f, "%s,%u,%u,%llu,%u,%u,%llu,%.1f\n",
                e->source == TRC_HDM ? "hdm" :
                e->source == TRC_TGEN ? "tgen" : "clst",
                (unsigned)e->sub, (unsigned)e->dir,
                (unsigned long long)e->addr, (unsigned)e->op_id,
                (unsigned)e->aux, (unsigned long long)e->ts,
                (double)e->ts * HDM_DRAIN_NS_PER_TICK);
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* Pure helpers                                                        */
/* ------------------------------------------------------------------ */

int hdm_offset_delta(const trace_evt_t *ev, unsigned n,
                     uint64_t pa_line_first, uint64_t walk_lines,
                     long long *out_delta, unsigned *out_ar,
                     unsigned *out_stride)
{
    if (out_ar)     *out_ar = 0;
    if (out_stride) *out_stride = 0;
    if (!ev || !out_delta || walk_lines == 0) return -1;

    /* The engine walks ascending and the ring is FIFO, so the ARs arrive in
     * walk order; no sort, which also means non-monotonic arrival is caught
     * rather than hidden. */
    uint64_t first = 0, prev = 0, stride = 0;
    unsigned nar = 0;
    int uniform = 1;
    for (unsigned i = 0; i < n; i++) {
        if (ev[i].source != TRC_HDM || ev[i].sub != HDM_PH_AR) continue;
        uint64_t a = ev[i].addr;
        if (nar == 0) {
            first = prev = a;
        } else {
            uint64_t d = (a > prev) ? a - prev : 0;
            if (d == 0)            uniform = 0;   /* repeat or backward */
            else if (stride == 0)  stride = d;
            else if (d != stride)  uniform = 0;
            prev = a;
        }
        nar++;
    }
    if (out_ar) *out_ar = nar;
    if (nar < 2) return -1;
    if (!uniform) return -1;
    if (stride == 0) return -1;
    if (out_stride) *out_stride = (unsigned)stride;

    /* One beat per stride-sized granule covering the walk. */
    uint64_t want = (walk_lines + stride - 1) / stride;
    if ((uint64_t)nar != want) return -1;

    *out_delta = (long long)first - (long long)pa_line_first;
    return 0;
}

unsigned hdm_pair_ar_r(const trace_evt_t *ev, unsigned n,
                       uint64_t *out, unsigned out_max,
                       unsigned *out_unmatched)
{
    unsigned unmatched = 0;
    if (out_unmatched) *out_unmatched = 0;
    if (!ev || !out || out_max == 0) return 0;

    /* One open AR per AXI id. The tap carries the full 12-bit a{r,w}id field
     * (hdm_monitor.h), so a table of 4096 cannot alias — the range guard below
     * is a bounds check, not a policy. 32 KiB of stack, once per cell. */
    enum { NID = 4096 };
    const uint64_t NONE = UINT64_MAX;
    uint64_t open[NID];
    for (unsigned i = 0; i < NID; i++) open[i] = NONE;

    unsigned nout = 0, nopen = 0;
    for (unsigned i = 0; i < n; i++) {
        const trace_evt_t *e = &ev[i];
        if (e->source != TRC_HDM) continue;
        unsigned id = e->op_id;
        if (id >= NID) continue;

        if (e->sub == HDM_PH_AR) {
            /* An id re-issued before its R arrived means the earlier AR's R
             * never got here (dropped, or the window cut it). Retire the old
             * one as unmatched and track the new one. */
            if (open[id] != NONE) unmatched++;
            else                  nopen++;
            open[id] = e->ts;
        } else if (e->sub == HDM_PH_R) {
            if (open[id] == NONE) continue;      /* R whose AR predates us */
            uint64_t ar_ts = open[id];
            open[id] = NONE;
            nopen--;
            if (e->ts < ar_ts) { unmatched++; continue; }  /* impossible order */
            if (nout < out_max) out[nout++] = e->ts - ar_ts;
            /* Beyond out_max the pair is real but not stored: it is NOT
             * unmatched, and counting it as such would make a truncated
             * capture look like a dropping one. */
        }
    }
    unmatched += nopen;                          /* still open at the end */
    if (out_unmatched) *out_unmatched = unmatched;
    return nout;
}
