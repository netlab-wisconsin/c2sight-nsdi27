/**
 * File: src/experiments/home_interference/hi_interf.c
 * Author: Peichen Guo
 * Description:
 *   The s0 interferer pool: see hi_interf.h for the contract and the two
 *   invariants (no store at line offset 0; teardown is go=0 then stop=1).
 *   Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md §2, §4.
 *
 *   The control block, the park spin and the wave pacing are copied from the
 *   bandwidth harness's pressure pool -- hbl_ctl_t / hbl_worker_fn /
 *   hbl_release / hbl_park / hbl_quit in
 *   src/experiments/host_hdm_bw_lat/host_hdm_bw_lat_probe.c:520-684 -- so the
 *   two experiments' "commanded aggregate bandwidth" means the same thing.
 *   The one thing NOT copied is the donor's #pragma GCC target("avx2"): the
 *   inner loop here is a scalar touch plus a clflushopt, and this file has to
 *   build and run under `make check` on a plain x86-64 laptop.
 *
 *   now_ns/now_s/sleepf are local statics, exactly as in the donor: L0's
 *   plat_timer.h carries the TSC path only, and the pacing clock must be
 *   CLOCK_MONOTONIC, so this is not a duplicated L0 primitive.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <immintrin.h>

#include "platform/plat_cpu.h"

#include "hi_chain.h"
#include "hi_flush.h"
#include "hi_interf.h"
#include "hi_window.h"

/* ---- local clock (see file header) ------------------------------------- */

static uint64_t hi_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static double hi_now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void hi_sleepf(double s)
{
    struct timespec ts = { (time_t)s, (long)((s - (double)(time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}

/* ---- control block and workers ----------------------------------------- */

/* One cache line per field, like the donor: go and chunk_id are written by
 * every worker on every chunk, and sharing a line with the read-mostly
 * pacing fields would put the whole block into a ping-pong. */
struct hi_interf_ctl {
    volatile uint64_t go;         /* 1 = work; 0 = park                      */
    char pad0[64 - sizeof(uint64_t)];
    volatile uint64_t stop;       /* 1 = exit; only read from the park spin  */
    char pad1[64 - sizeof(uint64_t)];
    volatile uint64_t start_ns;   /* pacing epoch                            */
    char pad2[64 - sizeof(uint64_t)];
    volatile uint64_t period_ns;  /* global WAVE period; 0 = unpaced         */
    char pad3[64 - sizeof(uint64_t)];
    volatile uint64_t chunk_id;   /* fetch_add per started chunk             */
    char pad4[64 - sizeof(uint64_t)];
    volatile uint64_t nworkers;   /* workers per wave (integer divide below) */
    char pad5[64 - sizeof(uint64_t)];
} __attribute__((aligned(64)));

struct hi_interf_worker {
    struct hi_interf_ctl   *ctl;
    const hi_interf_cfg_t  *cfg;
    int                     cpu;
    int                     tid;
    int                     nsweep;      /* ahead: stripe count; else 0      */
    pthread_t               thr;
    volatile int            ready;       /* 1 once pinned and in the loop    */
    volatile int            pin_err;     /* 1 = pin/ramp failed (pin_freq)   */
    volatile int            parked;      /* 1 = sitting at a spin loop       */
    volatile uint64_t       iters;
    volatile uint64_t       skipped;
    volatile uint64_t       covered;
    volatile uint64_t       overruns;
    volatile uint64_t       done_block;
} __attribute__((aligned(64)));

static volatile uint64_t g_hi_sink;      /* keeps the read groups' loads live */

/* ---- group predicates --------------------------------------------------- */

static int hi_is_ahead(hi_group_t g)
{
    return g == HI_G_AHEAD_RD || g == HI_G_AHEAD_WR;
}
/* WINDOW predicates span both semantics; the FLUSH predicate separates them. */
static int hi_is_behind(hi_group_t g)
{
    return g == HI_G_BEHIND_RD || g == HI_G_BEHIND_WR
        || g == HI_G_BEHIND_FLUSH_RD || g == HI_G_BEHIND_FLUSH_WR;
}
static int hi_is_unrel(hi_group_t g)
{
    return g == HI_G_UNREL_RD || g == HI_G_UNREL_WR;
}
static int hi_is_inwin(hi_group_t g)
{
    return g == HI_G_INWIN_RD || g == HI_G_INWIN_WR
        || g == HI_G_INWIN_FLUSH_RD || g == HI_G_INWIN_FLUSH_WR;
}
/* The canonical behind_/inwin_ groups HOLD (touch and keep); only the
 * archived _flush variants and unrel clflushopt after every touch. */
static int hi_is_noflush(hi_group_t g)
{
    return g == HI_G_BEHIND_RD || g == HI_G_BEHIND_WR
        || g == HI_G_INWIN_RD  || g == HI_G_INWIN_WR;
}
/* MISSING A GROUP HERE IS SILENT: a *_wr group left out runs the read path,
 * every gate passes, and only the CSV's group name says "write". */
static int hi_is_write(hi_group_t g)
{
    return g == HI_G_UNREL_WR || g == HI_G_AHEAD_WR
        || g == HI_G_BEHIND_WR || g == HI_G_BEHIND_FLUSH_WR
        || g == HI_G_INWIN_WR  || g == HI_G_INWIN_FLUSH_WR;
}

/* ONE touch.  The store lands at +HI_STORE_OFF and NOWHERE else: offset 0 is
 * the victim's chase pointer and a store there breaks the chain (hi_chain.h).
 * A read of offset 0 is harmless, so the read groups use it.
 *
 * @preserve picks the store FORM, not its target.  hi_chain's layout leaves
 * +HI_STORE_OFF dead -- one pointer per 64 B line, at offset 0 -- so a plain
 * byte store there is safe.  A caller whose victim buffer is dense with live
 * data has no dead offset to aim at: a path1 cache-hit chase ring is pointers
 * all the way across (8 per line), and a byte store anywhere in it corrupts a
 * pointer the victim will follow.  With @preserve the store becomes a
 * value-preserving read-modify-write, which still issues the RFO and still
 * invalidates every other copy -- the coherence conflict the *_wr groups
 * exist to create -- while changing no byte.  Both halves are volatile, so
 * neither the load nor the store may be elided. */
static inline void hi_touch(char *line, int wr, uint8_t val, uint64_t *sink,
                            int preserve)
{
    if (wr && preserve) {
        volatile uint64_t *p = (volatile uint64_t *)(line + HI_STORE_OFF);
        *p = *p;
    } else if (wr) {
        *(volatile uint8_t *)(line + HI_STORE_OFF) = val;
    } else {
        *sink += *(volatile uint64_t *)line;
    }
}

static inline uint64_t hi_cur(const hi_interf_cfg_t *cfg)
{
    return atomic_load_explicit(cfg->cur_block, memory_order_acquire);
}

/* Pin this worker.  With pin_freq the thread MUST also ramp to its top
 * P-state -- an un-ramped helper runs at a different P-state and skews both
 * its own rate and its snoop-response time (plat_cpu.h (a)) -- and a failure
 * is an error the pool reports.  Without it (the unit test on a laptop, where
 * cfg->cpus may not even exist) a failure is ignored: the test measures logic,
 * not placement.  Returns -1 if the caller should give up on this thread. */
static int hi_worker_pin(struct hi_interf_worker *w)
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

/* ---- paced worker: unrel_* and behind_* --------------------------------- */

static void *hi_paced_fn(void *argp)
{
    struct hi_interf_worker *w   = argp;
    const hi_interf_cfg_t   *cfg = w->cfg;
    struct hi_interf_ctl    *ctl = w->ctl;

    if (hi_worker_pin(w) != 0) return NULL;
    w->ready = 1;

    const int     wr     = hi_is_write(cfg->group);
    const int     behind = hi_is_behind(cfg->group);
    const int     inwin  = hi_is_inwin(cfg->group);
    const int     flush  = !hi_is_noflush(cfg->group);
    const uint8_t val    = (uint8_t)(w->tid + 1);
    uint64_t      s      = hi_mix64(&(uint64_t){ 0x5EED0000ull + (uint64_t)w->tid });
    uint64_t      sink   = 0;
    const uint64_t chunk = cfg->chunk_lines ? cfg->chunk_lines
                                            : HI_CHUNK_LINES;

    for (;;) {
        /* Defensive: the documented teardown drops go before it sets stop, so
         * the park spin below always sees it.  This second check costs one
         * load per chunk and makes "a thread misses stop" unreachable even if
         * a future caller sets stop on its own. */
        if (ctl->stop) break;
        while (!ctl->go) {
            w->parked = 1;
            if (ctl->stop) goto out;
            _mm_pause();
        }
        w->parked = 0;

        uint64_t my = __atomic_fetch_add(&ctl->chunk_id, 1, __ATOMIC_RELAXED);
        /* All workers of one wave share a deadline: the WAVE (all nworkers in
         * parallel) is the delivery unit.  A per-chunk deadline would
         * serialize the pool to one chunk per period -- nworkers times slower
         * than the target (donor, host_hdm_bw_lat_probe.c:573-579). */
        uint64_t wave = my / ctl->nworkers;
        uint64_t dl   = ctl->start_ns + wave * ctl->period_ns;

        uint64_t did = 0, skip = 0;
        for (uint64_t i = 0; i < chunk; i++) {
            char *line;
            if (behind) {
                long long gi = hi_window_pick_behind(hi_cur(cfg), cfg->wb_blocks,
                                                     hi_mix64(&s));
                if (gi < 0) { skip++; _mm_pause(); continue; }  /* empty window */
                /* Defense in depth on the cur_block contract (hi_interf.h):
                 * the picker's index is bounded by cur, so a victim that
                 * published cur > extent_blocks would aim this store past the
                 * end of the extent.  Skip and count it -- never store. */
                if ((uint64_t)gi >= cfg->extent_blocks * HI_LINES_PER_BLOCK) {
                    skip++; _mm_pause(); continue;
                }
                line = cfg->extent_base + (uint64_t)gi * HI_LINE;
            } else if (inwin && cfg->extent_lines) {
                /* Sub-block extent: draw uniformly over the whole thing.
                 * See hi_interf.h -- the victim here loops a resident ring
                 * smaller than one 2 MiB block, so it has no cursor to be
                 * inside of and the block-quantised window cannot name it. */
                line = cfg->extent_base
                     + (hi_mix64(&s) % cfg->extent_lines) * HI_LINE;
                hi_touch(line, wr, val, &sink, cfg->preserve_store);
                if (flush) hi_flush_line(line);
                did++;
                continue;
            } else if (inwin) {
                /* The window the victim is INSIDE. Unlike behind's, this
                 * window legitimately runs past the extent end near the end
                 * of a walk, so the picker is given the extent length and
                 * clamps there; the redundant bound below stays for the same
                 * defense-in-depth reason behind has it. */
                long long gi = hi_window_pick_inwin(hi_cur(cfg), cfg->w_in_blocks,
                                                    cfg->extent_blocks,
                                                    hi_mix64(&s));
                if (gi < 0) { skip++; _mm_pause(); continue; }  /* empty window */
                if ((uint64_t)gi >= cfg->extent_blocks * HI_LINES_PER_BLOCK) {
                    skip++; _mm_pause(); continue;
                }
                line = cfg->extent_base + (uint64_t)gi * HI_LINE;
            } else {
                line = cfg->unrel_base
                     + (hi_mix64(&s) % cfg->unrel_lines) * HI_LINE;
            }
            hi_touch(line, wr, val, &sink, cfg->preserve_store);
            /* Every paced iteration is touch+flush -- EXCEPT the hold_*
             * groups, whose whole point is that the copy stays resident.
             * For them `did` counts ISSUE volume: re-touches of a held line
             * are local hits and produce no memory traffic, so the achieved
             * "GiB/s" downstream is issue rate, not bandwidth. */
            if (flush) hi_flush_line(line);
            did++;
        }
        _mm_sfence();
        w->iters   += did;
        w->skipped += skip;

        /* Global-deadline pacing.  A park (go=0) breaks the wait within one
         * chunk period.  period == 0 means unpaced: never wait. */
        uint64_t period = ctl->period_ns;
        if (period) {
            uint64_t now = hi_now_ns();
            while (now < dl) {
                if (!ctl->go) break;
                if (dl - now > 200000ULL) {
                    struct timespec ts = { 0, (long)(dl - now - 50000ULL) };
                    nanosleep(&ts, NULL);
                    now = hi_now_ns();
                } else {
                    _mm_pause();
                    now = hi_now_ns();
                }
            }
        }
    }
out:
    __atomic_fetch_add(&g_hi_sink, sink, __ATOMIC_RELAXED);
    return NULL;
}

/* ---- slaved sweeper: ahead_* -------------------------------------------- */

/* Write this thread's stripe of block @c, no flush.  Returns the number of
 * lines written; stops early -- and says so by returning less than the full
 * stripe -- if @bail_on_probe is set and the probe enters @c mid-stripe
 * (checked every 64 lines), or the pool is parked/stopped. */
static uint64_t hi_write_stripe(struct hi_interf_worker *w, uint64_t c,
                                uint64_t *sink, int bail_on_probe)
{
    const hi_interf_cfg_t *cfg = w->cfg;
    struct hi_interf_ctl  *ctl = w->ctl;
    const int      wr       = hi_is_write(cfg->group);
    const int      preserve = cfg->preserve_store;
    const uint8_t  val      = (uint8_t)(w->tid + 1);
    const uint64_t stride   = (uint64_t)w->nsweep;
    /* LIST MODE (ldir_sf_busy ds §3.3): a block is @list_block ENTRIES of the
     * ring, and the ring wraps, so the block index is taken modulo the block
     * count HERE and nowhere else -- every counter, window and admission test
     * upstream stays monotone. */
    const int      listed = cfg->list != NULL;
    const uint64_t nline  = listed ? cfg->list_block : HI_LINES_PER_BLOCK;
    const uint64_t lbase  = listed
                          ? (c % (cfg->list_lines / cfg->list_block))
                            * cfg->list_block
                          : 0;
    char    *blk = listed ? NULL : cfg->extent_base + c * HI_BLOCK_BYTES;
    uint64_t n   = 0;
    for (uint64_t l = (uint64_t)w->tid; l < nline; l += stride) {
        char *line = listed ? (char *)(uintptr_t)cfg->list[lbase + l]
                            : blk + l * HI_LINE;
        /* ahead_* deliberately does NOT flush: the line must still be
         * remote-S / remote-M when the victim reads it (ds §2). */
        hi_touch(line, wr, val, sink, preserve);
        n++;
        /* ds 2026-08-21 §3.2 / §8: "probe 走过后立刻停手".  One shared load
         * per 64 lines; the cursor line is read-mostly and S in every cache,
         * so this costs nothing measurable. */
        if (bail_on_probe && (n & 63) == 0) {
            if (!ctl->go || ctl->stop) break;
            if (hi_cur(cfg) >= c) break;
        }
    }
    return n;
}

/* One pass over blocks 1..extent_blocks-1, this thread taking the lines with
 * (line index in block) % nsweep == tid.  Returns when the pass is done, or
 * early when the pool is parked or stopped.
 *
 * With cfg->redirty the "wait for admission" spin becomes a re-write loop
 * over the blocks already written and still ahead of the probe
 * (hi_interf.h). */
static void hi_sweep_once(struct hi_interf_worker *w, uint64_t *sink)
{
    const hi_interf_cfg_t *cfg = w->cfg;
    struct hi_interf_ctl  *ctl = w->ctl;

    /* LIST MODE HAS NO LAST BLOCK.  The ring wraps, so the probe laps it many
     * times inside one window and every lap needs its lines written again --
     * a line the probe already read is still valid in its own L1 otherwise,
     * and the re-visit would be a self-hit rather than the forward this row
     * measures.  So the sweep counts upward until the pool is parked, and the
     * admission test (hi_ahead_admit) does the rest exactly as before,
     * because both sides of it are monotone. */
    const uint64_t last = cfg->list ? UINT64_MAX : cfg->extent_blocks;
    for (uint64_t c = 1; c < last; c++) {
        /* Leave PROMPTLY on park/stop.  The admission spin below only runs
         * when the sweeper is more than wa blocks ahead; a victim still
         * publishing cur_block keeps hi_ahead_admit() at 0, so without this
         * test a stopped sweeper would walk every remaining block first --
         * seconds of stores on a multi-GiB extent, with pthread_join blocked
         * the whole time. */
        if (!ctl->go || ctl->stop) return;
        int a;
        for (;;) {
            a = hi_ahead_admit(hi_cur(cfg), c, cfg->wa_blocks);
            if (a != 1) break;
            /* a == 1: more than wa blocks ahead, wait for the victim.  THIS
             * is the one spin that could wait forever -- the victim stops
             * publishing at the end of a cell -- so it must also exit on park
             * (go=0) and on stop.  Without both exits hi_interf_park would
             * time out and hi_interf_stop's join would hang (hi_interf.h,
             * invariant 2). */
            if (!ctl->go || ctl->stop) return;
            if (!cfg->redirty) { _mm_pause(); continue; }
            /* redirty: walk the lead window [cur+1, c-1] once, re-writing
             * our stripe, then re-check admission.  Each block is dropped
             * the moment the probe enters it (hi_write_stripe bails), and
             * the walk is cut short as soon as block c becomes admissible so
             * the first pass of c is never delayed by a re-write pass. */
            uint64_t cur = hi_cur(cfg);
            for (uint64_t b = cur + 1; b < c; b++) {
                if (!ctl->go || ctl->stop) return;
                if (hi_cur(cfg) >= b) continue;          /* probe got there */
                w->iters += hi_write_stripe(w, b, sink, 1);
                if (hi_ahead_admit(hi_cur(cfg), c, cfg->wa_blocks) != 1)
                    break;                               /* c is admitted now */
            }
        }
        if (a < 0) {                       /* victim already reached block c */
            w->overruns++;
            continue;
        }

        uint64_t n = hi_write_stripe(w, c, sink, 0);
        w->iters += n;

        /* Check again on the way out: the victim may have caught up while we
         * were inside the block, which makes this coverage late, not ahead. */
        if (hi_cur(cfg) >= c) {
            w->overruns++;
        } else {
            w->covered    += n;
            w->done_block  = c;
        }
    }
}

static void *hi_ahead_fn(void *argp)
{
    struct hi_interf_worker *w   = argp;
    struct hi_interf_ctl    *ctl = w->ctl;

    if (hi_worker_pin(w) != 0) return NULL;
    w->ready = 1;

    /* Threads past HI_MAX_SWEEPERS idle for the whole cell (ds §4) -- unless
     * cfg.sweep_all made nsweep == nthreads, in which case every thread
     * sweeps its own stripe (hi_interf.h). */
    const int sweeper = (w->tid < w->nsweep);
    uint64_t  sink    = 0;

    for (;;) {
        if (ctl->stop) break;                       /* defensive, see paced fn */
        while (!ctl->go) {
            w->parked = 1;
            if (ctl->stop) goto out;
            _mm_pause();
        }
        w->parked = 0;

        if (sweeper) hi_sweep_once(w, &sink);

        /* The pass is finished (or was abandoned on park/stop).  Idle until
         * go drops, so the next release restarts the sweep at block 1 with
         * fresh counters instead of re-walking the extent behind the victim. */
        while (ctl->go) {
            w->parked = 1;
            if (ctl->stop) goto out;
            _mm_pause();
        }
    }
out:
    __atomic_fetch_add(&g_hi_sink, sink, __ATOMIC_RELAXED);
    return NULL;
}

/* ---- pool API ------------------------------------------------------------ */

static void hi_free(hi_interf_pool_t *p)
{
    free(p->ctl);
    free(p->w);
    p->ctl     = NULL;
    p->w       = NULL;
    p->running = 0;
}

static int hi_cfg_bad(const hi_interf_cfg_t *cfg)
{
    if (cfg->nthreads < 1 || !cfg->cpus)                       return 1;
    if (cfg->group <= HI_G_NONE || cfg->group >= HI_NGROUPS)   return 1;
    if (hi_is_unrel(cfg->group)
        && (!cfg->unrel_base || cfg->unrel_lines == 0))        return 1;  /* %0 */
    /* extent_lines selects the sub-block uniform draw, which needs neither a
     * block count nor a cursor -- the whole extent IS the window.  It is only
     * defined for inwin_*; the other two extent groups are cursor-relative by
     * construction and have no sub-block form. */
    const int uniform = hi_is_inwin(cfg->group) && cfg->extent_lines != 0;
    if (uniform && !cfg->extent_base)                          return 1;
    /* LIST MODE (ahead only) replaces the extent, so its own three fields are
     * what must be present.  A list whose length is not a whole number of
     * blocks would make the last block short and the probe's cursor
     * arithmetic -- consumed / list_block -- point at a block that does not
     * exist, which is silent and wrong rather than loud and wrong. */
    if (cfg->list) {
        if (!hi_is_ahead(cfg->group))                          return 1;
        if (cfg->list_lines == 0 || cfg->list_block == 0)      return 1;
        if (cfg->list_lines % cfg->list_block)                 return 1;
        if (!cfg->cur_block)                                   return 1;
    } else if (!uniform
        && (hi_is_behind(cfg->group) || hi_is_ahead(cfg->group)
            || hi_is_inwin(cfg->group))
        && (!cfg->extent_base || cfg->extent_blocks == 0
            || !cfg->cur_block))                               return 1;
    /* An empty in-window makes every draw a `skipped`, i.e. a `none` cell
     * wearing an `inwin` label. Refuse it here so the unit test can pin it
     * without the probe's CLI. */
    if (hi_is_inwin(cfg->group) && !uniform && cfg->w_in_blocks == 0)
                                                               return 1;
    return 0;
}

int hi_interf_start(hi_interf_pool_t *p, const hi_interf_cfg_t *cfg)
{
    if (!p || !cfg) return -1;
    memset(p, 0, sizeof(*p));
    if (hi_cfg_bad(cfg)) {
        fprintf(stderr, "[hi_interf] bad config (group %d, %d threads)\n",
                (int)cfg->group, cfg->nthreads);
        return -1;
    }

    p->cfg      = *cfg;
    p->nthreads = cfg->nthreads;
    p->nsweep   = hi_is_ahead(cfg->group)
                ? (cfg->sweep_all || cfg->nthreads < HI_MAX_SWEEPERS
                       ? cfg->nthreads : HI_MAX_SWEEPERS)
                : 0;

    p->ctl = aligned_alloc(64, sizeof(*p->ctl));
    p->w   = aligned_alloc(64, sizeof(*p->w) * (size_t)p->nthreads);
    if (!p->ctl || !p->w) { hi_free(p); return -1; }
    memset(p->ctl, 0, sizeof(*p->ctl));
    memset(p->w,   0, sizeof(*p->w) * (size_t)p->nthreads);
    p->ctl->nworkers = (uint64_t)p->nthreads;

    void *(*fn)(void *) = hi_is_ahead(cfg->group) ? hi_ahead_fn : hi_paced_fn;
    int spawned = 0;
    for (int i = 0; i < p->nthreads; i++) {
        p->w[i].ctl    = p->ctl;
        p->w[i].cfg    = &p->cfg;
        p->w[i].cpu    = cfg->cpus[i];
        p->w[i].tid    = i;
        p->w[i].nsweep = p->nsweep;
        if (pthread_create(&p->w[i].thr, NULL, fn, &p->w[i]) != 0) break;
        spawned++;
    }
    p->running = 1;                       /* so stop() can tear down partials */
    if (spawned != p->nthreads) {
        fprintf(stderr, "[hi_interf] pthread_create failed (%d/%d)\n",
                spawned, p->nthreads);
        p->nthreads = spawned;
        hi_interf_stop(p);
        return -1;
    }

    /* Wait for every worker to finish pinning.  Unbounded on purpose and
     * provably finite: the only work before ready=1 is plat_cpu_pin (a
     * syscall) and plat_cpu_ramp, which gives up after ~6 s. */
    for (int i = 0; i < p->nthreads; i++)
        while (!p->w[i].ready) hi_sleepf(0.001);

    for (int i = 0; i < p->nthreads; i++) {
        if (p->w[i].pin_err) {
            fprintf(stderr, "[hi_interf] cpu %d: pin+ramp failed\n", p->w[i].cpu);
            hi_interf_stop(p);
            return -1;
        }
    }
    return 0;
}

void hi_interf_release(hi_interf_pool_t *p, double target_gib_s)
{
    if (!p || !p->running) return;

    /* Counters are per cell: clear them here, while the workers are parked. */
    for (int i = 0; i < p->nthreads; i++) {
        p->w[i].iters      = 0;
        p->w[i].skipped    = 0;
        p->w[i].covered    = 0;
        p->w[i].overruns   = 0;
        p->w[i].done_block = 0;
    }

    if (target_gib_s < 0.0) {                        /* unpaced: full throttle */
        p->ctl->period_ns = 0;
    } else if (target_gib_s == 0.0) {
        return;                                      /* stays parked           */
    } else {
        double target_bps = target_gib_s * (double)(1ULL << 30);
        /* The period paces ONE WAVE, so it has to be derived from the chunk
         * the workers actually run -- a 16-line chunk on a 256-line period
         * would under-deliver by 16x, silently and under the same label. */
        uint64_t chunk    = p->cfg.chunk_lines ? p->cfg.chunk_lines
                                               : HI_CHUNK_LINES;
        double chunk_b    = (double)(chunk * HI_LINE);
        p->ctl->period_ns = (uint64_t)(chunk_b * (double)p->nthreads * 1e9
                                       / target_bps);
        if (p->ctl->period_ns < 1) p->ctl->period_ns = 1;
    }
    p->ctl->start_ns = hi_now_ns();
    __atomic_store_n(&p->ctl->chunk_id, 0, __ATOMIC_RELAXED);
    p->ctl->go = 1;
}

int hi_interf_park(hi_interf_pool_t *p)
{
    if (!p || !p->running) return 0;
    p->ctl->go = 0;
    double t0 = hi_now_s();
    for (;;) {
        int all = 1;
        for (int i = 0; i < p->nthreads; i++)
            if (!p->w[i].parked) { all = 0; break; }
        if (all) return 0;
        if (hi_now_s() - t0 > 5.0) {
            /* A worker is stuck mid-window: its counters are still moving, so
             * the cell's interferer numbers are not usable.  The caller sets
             * HI_GATE_PARK_TIMEOUT on this. */
            fprintf(stderr, "[hi_interf] park timeout: counters are suspect\n");
            return -1;
        }
        hi_sleepf(0.001);
    }
}

void hi_interf_stop(hi_interf_pool_t *p)
{
    if (!p || !p->running) return;
    /* go FIRST, then stop -- invariant 2 in hi_interf.h.  A worker only tests
     * stop from a spin loop it reaches with go==0, so setting stop while
     * go==1 would leave it running chunks forever and hang the join below. */
    p->ctl->go   = 0;
    p->ctl->stop = 1;
    for (int i = 0; i < p->nthreads; i++)
        pthread_join(p->w[i].thr, NULL);
    hi_free(p);
}

uint64_t hi_interf_done_block_now(const hi_interf_pool_t *p)
{
    uint64_t m = 0;
    if (!p || !p->running || p->nsweep <= 0) return 0;
    for (int i = 0; i < p->nsweep; i++) {
        uint64_t d = p->w[i].done_block;
        if (i == 0 || d < m) m = d;
    }
    return m;
}

void hi_interf_snap(hi_interf_pool_t *p, hi_interf_counts_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!p || !p->running) return;

    /* done_block FIRST, and this order is load-bearing for a LIVE snapshot.
     * A sweeper publishes covered before done_block (hi_sweep_once), so a
     * reader that takes done_block first can only pair it with a covered_lines
     * from the same block or later -- never with one from before it.  Reading
     * the sums first inverts that and lets a drain poll see "done_block == N"
     * next to the coverage of block N-1.
     *
     * The min is over the threads that actually sweep: done_block is the block
     * EVERY sweeper is past, and the idle threads sit at 0 and would drag it
     * to 0 (ds §4's coverage gate compares it against the victim's final
     * block). */
    for (int i = 0; i < p->nsweep; i++) {
        uint64_t d = p->w[i].done_block;
        if (i == 0 || d < out->done_block) out->done_block = d;
    }
    for (int i = 0; i < p->nthreads; i++) {
        out->iters         += p->w[i].iters;
        out->skipped       += p->w[i].skipped;
        out->covered_lines += p->w[i].covered;
        out->overruns      += p->w[i].overruns;
    }
}
