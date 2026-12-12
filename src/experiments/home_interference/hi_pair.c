/**
 * File: src/experiments/home_interference/hi_pair.c
 * Author: Peichen Guo
 * Description:
 *   The paired forwarding-pressure pool: see hi_pair.h for the contract and
 *   the two invariants (a consumer never reads a buffer being written;
 *   teardown is go=0 then stop=1).
 *   Design spec: doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md §3.4.
 *
 *   The control block, the park spin and the wave pacing are the SAME code
 *   shape as hi_interf.c's paced worker (which took them from
 *   host_hdm_bw_lat_probe.c:520-684), so "commanded aggregate GiB/s" means
 *   the same thing in all three pools.  What differs is only which side is
 *   paced and what one iteration touches.
 *
 *   NO AVX HERE, on purpose.  hip_worker_fn uses 256-bit loads because it has
 *   to saturate DRAM; this consumer is bounded by cross-core forward latency
 *   and outstanding-miss count, not by load width -- one 8 B load per 64 B
 *   line already costs a whole line transfer.  Scalar also keeps this file
 *   buildable under `make check` on a plain x86-64 laptop.
 *
 *   now_ns/now_s/sleepf are local statics for the same reason they are in
 *   hi_interf.c: the pacing clock must be CLOCK_MONOTONIC and L0's
 *   plat_timer.h carries the TSC path only.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <immintrin.h>

#include "platform/plat_cpu.h"

#include "hi_chain.h"      /* HI_LINE, HI_STORE_OFF, hi_mix64 */
#include "hi_cover.h"
#include "hi_pair.h"
#include "hi_window.h"     /* hi_window_pick_inwin: the shared window */

/* ---- local clock (see file header) ------------------------------------- */

static uint64_t hp_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static double hp_now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void hp_sleepf(double s)
{
    struct timespec ts = { (time_t)s, (long)((s - (double)(time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}

/* ---- control block, handshake slot, workers ---------------------------- */

/* One cache line per field, like both donors: go and chunk_id are written on
 * every chunk by every consumer, and sharing a line with the read-mostly
 * pacing fields would put the whole block into a ping-pong. */
struct hi_pair_ctl {
    volatile uint64_t go;         /* 1 = work; 0 = park                      */
    char pad0[64 - sizeof(uint64_t)];
    volatile uint64_t stop;       /* 1 = exit; only read from a spin         */
    char pad1[64 - sizeof(uint64_t)];
    volatile uint64_t start_ns;   /* pacing epoch                            */
    char pad2[64 - sizeof(uint64_t)];
    volatile uint64_t period_ns;  /* global WAVE period; 0 = unpaced         */
    char pad3[64 - sizeof(uint64_t)];
    volatile uint64_t chunk_id;   /* fetch_add per started consumer chunk    */
    char pad4[64 - sizeof(uint64_t)];
    volatile uint64_t nworkers;   /* consumers per wave (integer divide)     */
    char pad5[64 - sizeof(uint64_t)];
    volatile uint64_t write;      /* 1 = RFO at +HI_STORE_OFF then read the
                                   * stamp, 0 = load.  BOTH shapes (hi_pair.h) */
    char pad6[64 - sizeof(uint64_t)];
} __attribute__((aligned(64)));

/* ONE HANDSHAKE FLAG PER BUFFER, ON ITS OWN LINE (ds §3.4).  Two threads
 * write it and both of them are also streaming the buffer it guards; sharing
 * a line between the two flags of a pair, or between a flag and the data,
 * would add a second cross-core transfer per pass and put it inside the
 * quantity being measured. */
struct hi_pair_slot {
    volatile uint64_t filled;     /* 1 = holder done, the consumer's turn    */
    char pad[64 - sizeof(uint64_t)];
} __attribute__((aligned(64)));

struct hi_pair_worker {
    struct hi_pair_ctl  *ctl;
    const hi_pair_cfg_t *cfg;
    hi_pair_pool_t      *pool;    /* the retire thread reads pool->bms       */
    struct hi_pair_slot *slot;    /* the pair's two flags                    */
    char                *buf[2];  /* pair mode: the pair's two buffers       */
    /* LIST ARENA (ldir_sf_busy §3.4): the same two buffers as SLICES OF A
     * LINE LIST.  NULL in every other mode; when set, buf[] is unused. */
    volatile uint64_t *const *lbuf[2];
    uint64_t            *bm;      /* shared consumer: its cover ring bitmap  */
    uint64_t             prng;    /* shared consumer: hi_mix64 state         */
    int                  cpu;
    int                  tid;     /* pair index                              */
    int                  is_holder;
    int                  is_retire;
    int                  is_spin;      /* shared: parks forever (population) */
    pthread_t            thr;
    volatile int         ready;
    volatile int         pin_err;
    volatile int         parked;
    volatile uint64_t    lines;
    volatile uint64_t    rounds;  /* buffers filled (holder) / drained (cons)*/
    volatile uint64_t    stall_ns;
    volatile uint64_t    torn;
    volatile uint64_t    skipped;      /* shared consumer: empty-window draws */
    volatile uint64_t    cover_lines;  /* retire thread                       */
    volatile uint64_t    cover_blocks; /* retire thread                       */
} __attribute__((aligned(64)));

static volatile uint64_t g_hp_sink;   /* keeps the consumer's loads live     */

/* Pin this thread.  With pin_freq it MUST also ramp to its top P-state: an
 * un-ramped holder answers snoops from a downclocked core, which moves the
 * very latency this pool is the x axis of (plat_cpu.h (a)).  Without it (the
 * unit test, where the cpu ids may not exist) a failure is ignored: the test
 * measures the handshake, not the placement. */
static int hp_worker_pin(struct hi_pair_worker *w)
{
    if (w->cfg->pin_freq) {
        if (plat_cpu_pin_and_ramp(w->cpu) == 0) {   /* 0 == pinning failed */
            w->pin_err = 1;
            w->ready   = 1;
            return -1;
        }
    } else {
        (void)plat_cpu_pin(w->cpu);
    }
    return 0;
}

/* Wait until slot->filled == @want.  Returns 0 when it happened, -1 when the
 * pool parked or stopped first -- BOTH exits are load-bearing (invariant 2):
 * this is the one spin that would otherwise never end, because the party it
 * waits for parks at the end of every cell.  The waited nanoseconds are added
 * to *stall so the caller can report the stall fraction. */
static int hp_wait_flag(struct hi_pair_worker *w, struct hi_pair_slot *s,
                        uint64_t want, uint64_t *stall)
{
    if (s->filled == want) return 0;
    uint64_t t0 = hp_now_ns();
    while (s->filled != want) {
        if (!w->ctl->go || w->ctl->stop) return -1;
        _mm_pause();
    }
    *stall += hp_now_ns() - t0;
    return 0;
}

/* ---- the holder: fill a buffer, publish it, wait for it back ------------ */

/* One whole buffer, one store per line, at line offset 0.
 *
 * The value is the pair's GENERATION counter and that is not decoration: the
 * consumer compares every line of a pass against the first one, so a buffer
 * that carries two generations is a torn pass and gets counted (invariant 1).
 * A constant would make a torn pass indistinguishable from a clean one.
 *
 * The arena is this pool's own -- no chase chain, no dead-offset rule -- so
 * offset 0 is free to use and is the line's natural address. */
static void hp_fill(char *b, uint64_t bytes, uint64_t gen)
{
    for (uint64_t off = 0; off < bytes; off += HI_LINE)
        *(volatile uint64_t *)(b + off) = gen;
}

/* The same fill over a LIST of scattered lines.  Identical semantics -- one
 * store per line at offset 0, carrying the generation -- so the consumer's
 * torn-pass check works exactly as it does in the contiguous case. */
static void hp_fill_list(volatile uint64_t *const *lines, uint64_t n,
                         uint64_t gen)
{
    for (uint64_t i = 0; i < n; i++)
        *(volatile uint64_t *)(uintptr_t)lines[i] = gen;
}

static void *hp_holder_fn(void *argp)
{
    struct hi_pair_worker *w   = argp;
    struct hi_pair_ctl    *ctl = w->ctl;
    const hi_pair_cfg_t   *cfg = w->cfg;

    if (hp_worker_pin(w) != 0) return NULL;
    w->ready = 1;

    for (;;) {
        if (ctl->stop) break;
        while (!ctl->go) {
            w->parked = 1;
            if (ctl->stop) goto out;
            _mm_pause();
        }
        w->parked = 0;

        /* A fresh generation per released cell, so a stale line left in the
         * arena by the PREVIOUS cell cannot match this one's stamp. */
        uint64_t gen  = 1;
        int      cur  = 0;
        uint64_t st   = 0;

        while (ctl->go && !ctl->stop) {
            if (hp_wait_flag(w, &w->slot[cur], 0, &st) != 0) break;
            if (w->lbuf[cur]) hp_fill_list(w->lbuf[cur],
                                           cfg->buf_bytes / HI_LINE, gen++);
            else              hp_fill(w->buf[cur], cfg->buf_bytes, gen++);
            /* sfence, then publish.  x86 stores are already ordered, so this
             * is a COMPILER barrier that also documents the release: the
             * consumer must never see filled == 1 before the data. */
            _mm_sfence();
            w->slot[cur].filled = 1;
            w->lines  += cfg->buf_bytes / HI_LINE;
            w->rounds += 1;
            cur ^= 1;
        }
        w->stall_ns += st;
    }
out:
    return NULL;
}

/* ---- the shared shape: window draws and the retire thread -------------- */

/* One shared-mode chunk: @lines random lines of [cur+1, cur+wa], eight at a
 * time so the core keeps eight forwards in flight (the address of one does
 * not depend on the data of another).  A load reads offset 0 (harmless), a
 * store lands at +HI_STORE_OFF and NOWHERE else (hi_interf.h invariant 1).
 * Every touch sets its cover bit.  Exits early on park/stop when the window
 * is empty, because an empty window is otherwise a spin. */
static inline uint64_t hp_shared_chunk(struct hi_pair_worker *w, uint64_t lines,
                                       int write, uint64_t *skipped)
{
    const hi_pair_cfg_t *cfg = w->cfg;
    const uint8_t val = (uint8_t)(w->tid + 1);
    uint64_t sink = 0, done = 0;
    while (done < lines) {
        uint64_t cur = atomic_load_explicit(cfg->shared_cur,
                                            memory_order_acquire);
        long long gi[8];
        int k = 0;
        for (int i = 0; i < 8 && done + (uint64_t)k < lines; i++) {
            long long g = hi_window_pick_inwin(cur + 1, cfg->shared_wa,
                                               cfg->shared_blocks,
                                               hi_mix64(&w->prng));
            if (g < 0) { (*skipped)++; continue; }
            gi[k++] = g;
        }
        if (k == 0) {
            _mm_pause();
            if (!w->ctl->go || w->ctl->stop) break;
            continue;
        }
        for (int i = 0; i < k; i++) {
            char *line = cfg->shared_extent + (uint64_t)gi[i] * HI_LINE;
            if (write) *(volatile uint8_t *)(line + HI_STORE_OFF) = val;
            else       sink += *(const volatile uint64_t *)line;
        }
        for (int i = 0; i < k; i++) {
            uint64_t blk = (uint64_t)gi[i] / HI_LINES_PER_BLOCK;
            hi_cover_set(w->bm, hi_cover_slot(blk, cfg->shared_wa),
                         (uint64_t)gi[i] % HI_LINES_PER_BLOCK);
        }
        done += (uint64_t)k;
    }
    return sink;
}

/* The retire thread (shared mode).  Spins on the probe's cursor; for every
 * block b the probe has entered (b <= cur) and that has not been retired
 * yet, ORs every consumer's slot for b, adds the popcount to cover_lines and
 * clears the slot (hi_cover.h says why the ring has Wa+1 slots).  Block 0 is
 * never in the lead window and is skipped.  Exits its spin on park/stop like
 * every other thread here (invariant 2). */
static void *hp_retire_fn(void *argp)
{
    struct hi_pair_worker *w   = argp;
    struct hi_pair_ctl    *ctl = w->ctl;
    const hi_pair_cfg_t   *cfg = w->cfg;
    hi_pair_pool_t        *p   = w->pool;

    if (hp_worker_pin(w) != 0) return NULL;
    w->ready = 1;
    for (;;) {
        if (ctl->stop) break;
        while (!ctl->go) {
            w->parked = 1;
            if (ctl->stop) goto out;
            _mm_pause();
        }
        w->parked = 0;
        uint64_t last = 0;                 /* highest block retired this cell */
        while (ctl->go && !ctl->stop) {
            uint64_t cur = atomic_load_explicit(cfg->shared_cur,
                                                memory_order_acquire);
            if (cur >= cfg->shared_blocks) cur = cfg->shared_blocks - 1;
            while (last < cur) {
                uint64_t b = last + 1;
                w->cover_lines  += hi_cover_retire(p->bms, p->npairs,
                                                   hi_cover_slot(b, cfg->shared_wa));
                w->cover_blocks += 1;
                last = b;
            }
            _mm_pause();
        }
    }
out:
    return NULL;
}

/* A SPINNER: pinned, ramped, and parked for the pool's whole life.  It is
 * the pair-holder's core kept awake in shared mode (hi_pair.h, holder_cpus),
 * nothing else -- it never touches memory. */
static void *hp_spin_fn(void *argp)
{
    struct hi_pair_worker *w   = argp;
    struct hi_pair_ctl    *ctl = w->ctl;
    if (hp_worker_pin(w) != 0) return NULL;
    w->ready  = 1;
    w->parked = 1;
    while (!ctl->stop) _mm_pause();
    return NULL;
}

/* ---- the consumer: paced reader, one chunk per wave -------------------- */

/* One chunk of a published buffer.  Eight independent accumulator chains so
 * the core keeps many forwards outstanding at once; one 8 B load per 64 B
 * line, because the line transfer -- not the load width -- is the cost.
 * @first is the generation the pass started on; a line that disagrees is a
 * torn line (invariant 1). */
static inline uint64_t hp_read_chunk(const char *c, uint64_t lines,
                                     uint64_t first, uint64_t *torn)
{
    uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0;
    uint64_t a4 = 0, a5 = 0, a6 = 0, a7 = 0;
    uint64_t bad = 0, i = 0;

    for (; i + 8 <= lines; i += 8) {
        uint64_t v0 = *(const volatile uint64_t *)(c + (i + 0) * HI_LINE);
        uint64_t v1 = *(const volatile uint64_t *)(c + (i + 1) * HI_LINE);
        uint64_t v2 = *(const volatile uint64_t *)(c + (i + 2) * HI_LINE);
        uint64_t v3 = *(const volatile uint64_t *)(c + (i + 3) * HI_LINE);
        uint64_t v4 = *(const volatile uint64_t *)(c + (i + 4) * HI_LINE);
        uint64_t v5 = *(const volatile uint64_t *)(c + (i + 5) * HI_LINE);
        uint64_t v6 = *(const volatile uint64_t *)(c + (i + 6) * HI_LINE);
        uint64_t v7 = *(const volatile uint64_t *)(c + (i + 7) * HI_LINE);
        a0 += v0; a1 += v1; a2 += v2; a3 += v3;
        a4 += v4; a5 += v5; a6 += v6; a7 += v7;
        bad += (v0 != first) + (v1 != first) + (v2 != first) + (v3 != first)
             + (v4 != first) + (v5 != first) + (v6 != first) + (v7 != first);
    }
    for (; i < lines; i++) {
        uint64_t v = *(const volatile uint64_t *)(c + i * HI_LINE);
        a0  += v;
        bad += (v != first);
    }
    *torn += bad;
    return a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
}

/* The consumer's chunk over a LIST.  Eight independent chains again, but the
 * addresses come from the list rather than from an offset, so the loop cannot
 * be the same code with a stride -- a scattered list has no stride.  The torn
 * check is identical. */
static inline uint64_t hp_read_chunk_list(volatile uint64_t *const *lines,
                                          uint64_t n, uint64_t first,
                                          uint64_t *torn)
{
    uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0;
    uint64_t a4 = 0, a5 = 0, a6 = 0, a7 = 0;
    uint64_t bad = 0, i = 0;

    for (; i + 8 <= n; i += 8) {
        uint64_t v0 = *(const volatile uint64_t *)lines[i + 0];
        uint64_t v1 = *(const volatile uint64_t *)lines[i + 1];
        uint64_t v2 = *(const volatile uint64_t *)lines[i + 2];
        uint64_t v3 = *(const volatile uint64_t *)lines[i + 3];
        uint64_t v4 = *(const volatile uint64_t *)lines[i + 4];
        uint64_t v5 = *(const volatile uint64_t *)lines[i + 5];
        uint64_t v6 = *(const volatile uint64_t *)lines[i + 6];
        uint64_t v7 = *(const volatile uint64_t *)lines[i + 7];
        a0 += v0; a1 += v1; a2 += v2; a3 += v3;
        a4 += v4; a5 += v5; a6 += v6; a7 += v7;
        bad += (v0 != first) + (v1 != first) + (v2 != first) + (v3 != first)
             + (v4 != first) + (v5 != first) + (v6 != first) + (v7 != first);
    }
    for (; i < n; i++) {
        uint64_t v = *(const volatile uint64_t *)lines[i];
        a0  += v;
        bad += (v != first);
    }
    *torn += bad;
    return a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
}

/* The consumer's chunk when it WRITES (ldir_sf_busy ds §14.3, the pin pool).
 * Per line: the byte store at +HI_STORE_OFF FIRST, the offset-0 stamp read
 * SECOND.  The order is the construction, not a style choice --
 *
 *   store first: the RFO pulls the whole line into THIS core in M, the
 *                holder's copy is invalidated, and the snoop-filter entry
 *                survives, refreshed, with one owner;
 *   read first:  the load makes it a TWO-CORE S line, and a two-core S line
 *                is tracked in the LLC instead of the snoop filter
 *                ([Z24]'s rule, log/sf_ed_td/) -- the way this pool exists to
 *                pin would be released on the first touch.
 *
 * The stamp read is still invariant 1's check, and it is a local hit after the
 * store, so it costs nothing on top.  Eight lines at a time, like every other
 * chunk here, so the core keeps eight RFOs in flight. */
static inline uint64_t hp_write_chunk_list(volatile uint64_t *const *lines,
                                           uint64_t n, uint8_t val,
                                           uint64_t first, uint64_t *torn)
{
    uint64_t a0 = 0, bad = 0, i = 0;

    for (; i + 8 <= n; i += 8) {
        for (int k = 0; k < 8; k++)
            *(volatile uint8_t *)((char *)(uintptr_t)lines[i + k]
                                  + HI_STORE_OFF) = val;
        for (int k = 0; k < 8; k++) {
            uint64_t v = *(const volatile uint64_t *)lines[i + k];
            a0  += v;
            bad += (v != first);
        }
    }
    for (; i < n; i++) {
        *(volatile uint8_t *)((char *)(uintptr_t)lines[i] + HI_STORE_OFF) = val;
        uint64_t v = *(const volatile uint64_t *)lines[i];
        a0  += v;
        bad += (v != first);
    }
    *torn += bad;
    return a0;
}

/* The same, over a contiguous buffer.  Kept beside hp_read_chunk() so the two
 * pair-mode shapes stay symmetric; no caller in this repo uses it yet. */
static inline uint64_t hp_write_chunk(char *c, uint64_t lines, uint8_t val,
                                      uint64_t first, uint64_t *torn)
{
    uint64_t a0 = 0, bad = 0, i = 0;

    for (; i + 8 <= lines; i += 8) {
        for (int k = 0; k < 8; k++)
            *(volatile uint8_t *)(c + (i + k) * HI_LINE + HI_STORE_OFF) = val;
        for (int k = 0; k < 8; k++) {
            uint64_t v = *(const volatile uint64_t *)(c + (i + k) * HI_LINE);
            a0  += v;
            bad += (v != first);
        }
    }
    for (; i < lines; i++) {
        *(volatile uint8_t *)(c + i * HI_LINE + HI_STORE_OFF) = val;
        uint64_t v = *(const volatile uint64_t *)(c + i * HI_LINE);
        a0  += v;
        bad += (v != first);
    }
    *torn += bad;
    return a0;
}

static void *hp_consumer_fn(void *argp)
{
    struct hi_pair_worker *w   = argp;
    struct hi_pair_ctl    *ctl = w->ctl;
    const hi_pair_cfg_t   *cfg = w->cfg;

    if (hp_worker_pin(w) != 0) return NULL;
    w->ready = 1;

    const uint64_t chunk_lines = cfg->chunk_bytes / HI_LINE;
    uint64_t       sink = 0;

    for (;;) {
        if (ctl->stop) break;
        while (!ctl->go) {
            w->parked = 1;
            if (ctl->stop) goto out;
            _mm_pause();
        }
        w->parked = 0;

        int      cur   = 0;
        uint64_t pos   = 0;      /* byte offset inside the current buffer */
        uint64_t first = 0;      /* this pass's generation stamp          */
        uint64_t st    = 0;
        uint64_t torn  = 0;
        uint64_t skip  = 0;

        while (ctl->go && !ctl->stop) {
            /* ONE CHUNK PER WAVE.  The wave (all consumers in parallel) is
             * the delivery unit, exactly as in the streaming pools: a
             * per-chunk deadline would serialize the pool to one chunk per
             * period, npairs times slower than the target. */
            uint64_t my   = __atomic_fetch_add(&ctl->chunk_id, 1,
                                               __ATOMIC_RELAXED);
            uint64_t wave = my / ctl->nworkers;
            uint64_t dl   = ctl->start_ns + wave * ctl->period_ns;

            if (cfg->shared_extent) {
                /* The shared shape: no handshake, no buffer -- the window
                 * IS the address source (file header). */
                sink += hp_shared_chunk(w, chunk_lines, (int)ctl->write, &skip);
                w->lines += chunk_lines;
            } else {
                if (pos == 0) {
                    if (hp_wait_flag(w, &w->slot[cur], 1, &st) != 0) break;
                    /* The pass's stamp, read BEFORE the chunk loop so the
                     * comparison inside it is against a value from this
                     * pass. */
                    first = w->lbuf[cur]
                          ? *(const volatile uint64_t *)w->lbuf[cur][0]
                          : *(const volatile uint64_t *)w->buf[cur];
                }
                const uint8_t sval = (uint8_t)(w->tid + 1);
                if (w->lbuf[cur])
                    sink += ctl->write
                          ? hp_write_chunk_list(w->lbuf[cur] + pos / HI_LINE,
                                                chunk_lines, sval, first, &torn)
                          : hp_read_chunk_list(w->lbuf[cur] + pos / HI_LINE,
                                               chunk_lines, first, &torn);
                else
                    sink += ctl->write
                          ? hp_write_chunk(w->buf[cur] + pos, chunk_lines,
                                           sval, first, &torn)
                          : hp_read_chunk(w->buf[cur] + pos, chunk_lines, first,
                                          &torn);
                w->lines += chunk_lines;

                pos += cfg->chunk_bytes;
                if (pos >= cfg->buf_bytes) {
                    pos = 0;
                    /* Hand the buffer back.  The holder's next write of
                     * these lines is the INVALIDATION half of the round
                     * trip. */
                    w->slot[cur].filled = 0;
                    w->rounds += 1;
                    cur ^= 1;
                }
            }

            uint64_t period = ctl->period_ns;
            if (period) {
                uint64_t now = hp_now_ns();
                while (now < dl) {
                    if (!ctl->go) break;
                    if (dl - now > 200000ULL) {
                        struct timespec ts = { 0, (long)(dl - now - 50000ULL) };
                        nanosleep(&ts, NULL);
                        now = hp_now_ns();
                    } else {
                        _mm_pause();
                        now = hp_now_ns();
                    }
                }
            }
        }
        w->stall_ns += st;
        w->torn     += torn;
        w->skipped  += skip;
    }
out:
    __atomic_fetch_add(&g_hp_sink, sink, __ATOMIC_RELAXED);
    return NULL;
}

/* ---- pool API ----------------------------------------------------------- */

static void hp_free(hi_pair_pool_t *p)
{
    if (p->w)
        for (int i = 0; i < p->nthr; i++) free(p->w[i].bm);
    free(p->ctl);
    free(p->w);
    free(p->slot);
    free(p->bms);
    p->ctl     = NULL;
    p->w       = NULL;
    p->slot    = NULL;
    p->bms     = NULL;
    p->running = 0;
}

static int hp_cfg_bad(const hi_pair_cfg_t *cfg)
{
    if (cfg->npairs < 1)                                  return 1;
    if (!cfg->consumer_cpus)                              return 1;
    if (cfg->chunk_bytes == 0
        || cfg->chunk_bytes % HI_LINE != 0)               return 1;
    if (cfg->shared_extent) {
        /* The shared shape needs all four of its parts: a window that can
         * hold block >= 1, a non-empty lead, a cursor to be relative to, and
         * a cpu for the thread that turns the bitmaps into press_cover.
         * Half of it would run and report a cover of 0 under a `shared`
         * label. */
        if (cfg->shared_blocks < 2 || cfg->shared_wa == 0
            || !cfg->shared_cur || cfg->cover_cpu < 0)        return 1;
        return 0;
    }
    if (!cfg->holder_cpus)                                return 1;
    /* LIST ARENA (ldir_sf_busy §3.4) replaces the contiguous one; exactly one
     * of the two must be given.  A list SHORT of 2 x npairs x buf_lines is
     * refused rather than wrapped: a wrapped buffer would put two pairs on one
     * line, and those reads would be plain L3 hits instead of the forwards the
     * x axis counts. */
    if (cfg->arena_lines) {
        if (cfg->arena)                                   return 1;
        if (cfg->buf_bytes == 0
            || cfg->buf_bytes % cfg->chunk_bytes != 0)    return 1;
        if (cfg->arena_count
            < (uint64_t)(2 * cfg->npairs) * (cfg->buf_bytes / HI_LINE))
                                                          return 1;
    } else {
        if (!cfg->arena)                                  return 1;
        /* A buf_bytes that is not a whole number of chunks would leave the
         * last chunk of every pass running past the end of the buffer. */
        if (cfg->buf_bytes == 0
            || cfg->buf_bytes % cfg->chunk_bytes != 0)    return 1;
    }
    /* Distinct physical cores: a pair on one core's two SMT threads shares an
     * L2 and forwards nothing.  This cannot see topology, so it only catches
     * the literal case -- the caller checks the sibling case. */
    for (int i = 0; i < cfg->npairs; i++)
        if (cfg->consumer_cpus[i] == cfg->holder_cpus[i]) return 1;
    return 0;
}

int hi_pair_start(hi_pair_pool_t *p, const hi_pair_cfg_t *cfg)
{
    if (!p || !cfg) return -1;
    memset(p, 0, sizeof(*p));
    if (hp_cfg_bad(cfg)) {
        fprintf(stderr, "[hi_pair] bad config (%d pairs, buf %llu, chunk "
                "%llu)\n", cfg ? cfg->npairs : 0,
                (unsigned long long)(cfg ? cfg->buf_bytes : 0),
                (unsigned long long)(cfg ? cfg->chunk_bytes : 0));
        return -1;
    }

    p->cfg    = *cfg;
    p->npairs = cfg->npairs;
    p->shared = (cfg->shared_extent != NULL);

    int nspin = (p->shared && cfg->holder_cpus) ? p->npairs : 0;
    int nthr  = p->shared ? p->npairs + 1 + nspin : 2 * p->npairs;
    p->nthr = nthr;
    p->ctl  = aligned_alloc(64, sizeof(*p->ctl));
    p->w    = aligned_alloc(64, sizeof(*p->w) * (size_t)nthr);
    p->slot = aligned_alloc(64, sizeof(*p->slot) * (size_t)(2 * p->npairs));
    p->bms  = calloc((size_t)p->npairs, sizeof(*p->bms));
    if (!p->ctl || !p->w || !p->slot || !p->bms) { hp_free(p); return -1; }
    memset(p->ctl,  0, sizeof(*p->ctl));
    memset(p->w,    0, sizeof(*p->w) * (size_t)nthr);
    memset(p->slot, 0, sizeof(*p->slot) * (size_t)(2 * p->npairs));
    p->ctl->nworkers = (uint64_t)p->npairs;      /* consumers pace the wave */

    /* Threads 0..npairs-1 are the consumers.  PAIR mode: npairs..2*npairs-1
     * are the holders, and both members of pair i point at the SAME two
     * slots and the same two buffers -- that shared view is the handshake.
     * SHARED mode: thread npairs is the retire thread, and every consumer
     * owns one cover ring bitmap the retire thread reads through p->bms. */
    for (int i = 0; i < nthr; i++) {
        int pair = i % p->npairs;
        p->w[i].ctl       = p->ctl;
        p->w[i].cfg       = &p->cfg;
        p->w[i].pool      = p;
        p->w[i].tid       = pair;
        p->w[i].parked    = 1;
        if (p->shared) {
            p->w[i].is_retire = (i == p->npairs);
            p->w[i].is_spin   = (i > p->npairs);
            p->w[i].cpu       = p->w[i].is_retire ? cfg->cover_cpu
                              : p->w[i].is_spin   ? cfg->holder_cpus[i - p->npairs - 1]
                              : cfg->consumer_cpus[pair];
            if (!p->w[i].is_retire && !p->w[i].is_spin) {
                size_t words = hi_cover_words(cfg->shared_wa);
                p->w[i].bm = aligned_alloc(64, ((words * 8 + 63) / 64) * 64);
                if (!p->w[i].bm) { hp_free(p); return -1; }
                memset(p->w[i].bm, 0, words * 8);
                p->w[i].prng = 0x5EED0000ull + (uint64_t)pair;
                p->bms[pair] = p->w[i].bm;
            }
        } else {
            p->w[i].slot      = &p->slot[2 * pair];
            if (cfg->arena_lines) {
                uint64_t bl = cfg->buf_bytes / HI_LINE;
                p->w[i].lbuf[0] = cfg->arena_lines + (uint64_t)(2 * pair) * bl;
                p->w[i].lbuf[1] = cfg->arena_lines
                                + (uint64_t)(2 * pair + 1) * bl;
            } else {
                p->w[i].buf[0] = cfg->arena
                               + (uint64_t)(2 * pair) * cfg->buf_bytes;
                p->w[i].buf[1] = cfg->arena
                               + (uint64_t)(2 * pair + 1) * cfg->buf_bytes;
            }
            p->w[i].is_holder = (i >= p->npairs);
            p->w[i].cpu       = p->w[i].is_holder ? cfg->holder_cpus[pair]
                                                  : cfg->consumer_cpus[pair];
        }
    }

    p->running = 1;                     /* so stop() can tear down partials */
    int spawned = 0;
    for (int i = 0; i < nthr; i++) {
        void *(*fn)(void *) = p->w[i].is_spin   ? hp_spin_fn
                            : p->w[i].is_retire ? hp_retire_fn
                            : p->w[i].is_holder ? hp_holder_fn
                            : hp_consumer_fn;
        if (pthread_create(&p->w[i].thr, NULL, fn, &p->w[i]) != 0) break;
        spawned++;
    }
    if (spawned != nthr) {
        fprintf(stderr, "[hi_pair] pthread_create failed (%d/%d)\n",
                spawned, nthr);
        p->npairs = 0;                  /* stop() joins only what spawned   */
        p->nthr   = spawned;
        for (int i = 0; i < spawned; i++) {
            p->ctl->go   = 0;
            p->ctl->stop = 1;
            pthread_join(p->w[i].thr, NULL);
        }
        hp_free(p);
        return -1;
    }

    /* Unbounded on purpose and provably finite: the only work before ready=1
     * is plat_cpu_pin (a syscall) and plat_cpu_ramp, which gives up after
     * ~6 s. */
    for (int i = 0; i < nthr; i++)
        while (!p->w[i].ready) hp_sleepf(0.001);

    for (int i = 0; i < nthr; i++) {
        if (p->w[i].pin_err) {
            fprintf(stderr, "[hi_pair] cpu %d: pin+ramp failed\n", p->w[i].cpu);
            hi_pair_stop(p);
            return -1;
        }
    }
    return 0;
}

void hi_pair_release(hi_pair_pool_t *p, double target_gib_s)
{
    hi_pair_release2(p, target_gib_s, 0);
}

void hi_pair_release2(hi_pair_pool_t *p, double target_gib_s, int write)
{
    if (!p || !p->running) return;

    int nthr = p->nthr;
    for (int i = 0; i < nthr; i++) {
        p->w[i].lines        = 0;
        p->w[i].rounds       = 0;
        p->w[i].stall_ns     = 0;
        p->w[i].torn         = 0;
        p->w[i].skipped      = 0;
        p->w[i].cover_lines  = 0;
        p->w[i].cover_blocks = 0;
        /* A stale bit from the previous cell would be counted against this
         * one's first blocks.  Cleared HERE, while every thread is parked. */
        if (p->w[i].bm)
            memset(p->w[i].bm, 0, hi_cover_words(p->cfg.shared_wa) * 8);
    }
    p->ctl->write = write ? 1 : 0;
    /* RESET THE HANDSHAKE, and it has to happen here rather than at park: a
     * cell that ended mid-pass leaves one flag at 1, and the next cell's
     * holder would then start on the OTHER buffer while its consumer starts
     * on this one -- the two would run one buffer out of phase for the whole
     * cell, and nothing downstream would say so. */
    for (int i = 0; i < 2 * p->npairs; i++) p->slot[i].filled = 0;

    if (target_gib_s < 0.0) {                        /* unpaced consumers   */
        p->ctl->period_ns = 0;
    } else if (target_gib_s == 0.0) {
        return;                    /* both sides stay parked (hi_pair.h)    */
    } else {
        double target_bps = target_gib_s * (double)(1ULL << 30);
        p->ctl->period_ns = (uint64_t)((double)p->cfg.chunk_bytes
                                       * (double)p->npairs * 1e9 / target_bps);
        if (p->ctl->period_ns < 1) p->ctl->period_ns = 1;
    }
    p->ctl->start_ns = hp_now_ns();
    __atomic_store_n(&p->ctl->chunk_id, 0, __ATOMIC_RELAXED);
    p->ctl->go = 1;
}

int hi_pair_park(hi_pair_pool_t *p)
{
    if (!p || !p->running) return 0;
    p->ctl->go = 0;
    double t0 = hp_now_s();
    for (;;) {
        int all = 1;
        for (int i = 0; i < p->nthr; i++)
            if (!p->w[i].parked) { all = 0; break; }
        if (all) return 0;
        if (hp_now_s() - t0 > 5.0) {
            fprintf(stderr, "[hi_pair] park timeout: counters are suspect\n");
            return -1;
        }
        hp_sleepf(0.001);
    }
}

void hi_pair_stop(hi_pair_pool_t *p)
{
    if (!p || !p->running) return;
    /* go FIRST, then stop -- invariant 2.  A thread only tests stop from a
     * spin it reaches with go == 0, so setting stop while go == 1 would leave
     * it working forever and hang the join below. */
    p->ctl->go   = 0;
    p->ctl->stop = 1;
    for (int i = 0; i < p->nthr; i++)
        pthread_join(p->w[i].thr, NULL);
    hp_free(p);
}

int hi_pair_set_arena(hi_pair_pool_t *p, volatile uint64_t *const *lines,
                      uint64_t count)
{
    if (!p || !p->w || !lines) return -1;
    if (!p->cfg.arena_lines) return -1;      /* not a list-arena pool */

    const uint64_t bl = p->cfg.buf_bytes / HI_LINE;
    if (count < (uint64_t)(2 * p->cfg.npairs) * bl) return -1;

    /* The SAME slicing hi_pair_start() does, and it is written once more here
     * rather than shared because the two run at different times: start owns a
     * pool that does not exist yet, this owns one that is parked.  The unit
     * test pins that they agree. */
    for (int i = 0; i < p->nthr; i++) {
        int pair = i % p->npairs;            /* hi_pair_start's own mapping */
        p->w[i].lbuf[0] = lines + (uint64_t)(2 * pair) * bl;
        p->w[i].lbuf[1] = lines + (uint64_t)(2 * pair + 1) * bl;
    }
    p->cfg.arena_lines = lines;
    p->cfg.arena_count = count;
    return 0;
}

void hi_pair_snap(hi_pair_pool_t *p, hi_pair_counts_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!p || !p->running) return;
    for (int i = 0; i < p->nthr; i++) {
        if (p->w[i].is_spin) {
            continue;
        } else if (p->w[i].is_retire) {
            out->cover_lines  += p->w[i].cover_lines;
            out->cover_blocks += p->w[i].cover_blocks;
        } else if (p->w[i].is_holder) {
            out->holder_lines    += p->w[i].lines;
            out->fills           += p->w[i].rounds;
            out->holder_stall_ns += p->w[i].stall_ns;
        } else {
            out->consumer_lines    += p->w[i].lines;
            out->passes            += p->w[i].rounds;
            out->consumer_stall_ns += p->w[i].stall_ns;
            out->torn_lines        += p->w[i].torn;
            out->shared_skipped    += p->w[i].skipped;
        }
    }
}
