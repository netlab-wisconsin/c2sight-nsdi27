/**
 * File: src/experiments/cha_imc_bottleneck/gd_press.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The issue-paced pressure pool. Contract, and the two invariants it exists
 *   to protect, in gd_press.h. Design spec:
 *   doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §3.3; execution plan
 *   doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md §4 (the pacer) and §5
 *   (why the solo windows run ballast instead of parking).
 *
 *   The park spin, the ready/parked handshake and the go-then-stop teardown
 *   are the repo's standing pool shape -- hi_interf.c (itself copied from
 *   hbl_* in src/experiments/host_hdm_bw_lat/host_hdm_bw_lat_probe.c:520-684)
 *   -- so "the workers are parked" means the same thing in both experiments.
 *   Four things are deliberately NOT copied from it:
 *
 *   (1) THE PACER. hi_interf paces a WAVE: nthreads x chunk_lines land in one
 *       burst and only the period moves. ds §3.3 asks for the opposite, and
 *       the burst-granularity trap is on record (path1 log.md, 2026-08-20: a
 *       256-line chunk at a fixed rate invalidates a small victim ring whole
 *       and then leaves it alone, so the victim's p50 never sees the
 *       conflict). Here every worker keeps its OWN TSC deadline and the token
 *       is @group lines -- 8 by default, 512 B -- so the offered load is
 *       smooth at the microsecond scale rather than lumpy at the millisecond
 *       one.
 *
 *   (2) THE CLOCK. hi_interf paces on CLOCK_MONOTONIC because its period is
 *       tens of microseconds. A 512 B token at 10 GB/s is ~51 ns per worker,
 *       which is inside a clock_gettime call; the deadline therefore has to
 *       be TSC, read with a bare __rdtsc() (no lfence, no rdtscp -- this is a
 *       pacing clock, not a measurement bracket). The 5 s park timeout below
 *       is wall time and stays on CLOCK_MONOTONIC, exactly as in the donor:
 *       L0's plat_timer.h carries the TSC path only, so the two local statics
 *       are not a duplicated L0 primitive.
 *
 *   (3) NO WRAP, EVER. hi_interf draws lines at random from a window and a
 *       re-draw is harmless there. Here a second read of a line is a hit in
 *       this worker's own cache: it moves no bytes, but it still counts as a
 *       completed op and inflates the achieved GB/s that IS the figure's x
 *       axis (ds §7.3). So the worker walks its slice FORWARD and, when it
 *       runs out, raises @starved and falls through to ballast. The cell is
 *       then voided by GD_G_NO_REUSE; it is never quietly re-read.
 *
 *   (4) NO STORES. ds §3.3 makes this pool read-only, and the slice's lines
 *       are the same objects gd_probe writes its chase pointers into
 *       (gd_probe.h): offset 0 of every line holds a VA. A store anywhere in
 *       a pressure line would also turn the pressure op from a DIR_LOOKUP
 *       read into an RFO and move the very path identity G_COLD_PRESS gates
 *       on. Every access here is a volatile LOAD of offset 0.
 *
 *   THE DEADLINE IS FIXED POINT, AND IT DOES NOT BANK A BURST. The deadline
 *   is kept as (base TSC + q16 offset) rather than a double: this box has run
 *   for weeks, so a TSC value is already ~1e16 ticks and a double's 53-bit
 *   mantissa cannot hold one exactly, which would quantise a 51 ns token to
 *   nothing. And when a worker falls behind by more than one token -- a
 *   preemption, an SMI, a slow DRAM window -- the epoch is REBASED instead of
 *   letting the debt accumulate. A token bucket that banks its debt answers a
 *   stall with a catch-up burst, which is precisely the shape (1) exists to
 *   avoid. The lost bytes show up as achieved < target and G_RATE decides.
 *
 *   BALLAST IS A REGISTER-ONLY LOOP. It touches no memory at all: its whole
 *   job is to hold the core in the same active C-state and turbo bin as a
 *   loaded window, so that delta_p50_ns does not contain "the probe core
 *   clocked up because its neighbours went idle" (measured on this machine at
 *   2.3 ns on a 67 ns access, ramp floor 21 vs 24-25 ns -- plan §5). It also
 *   carries no _mm_pause, for the same reason: pause is a hint to yield the
 *   pipeline, and a yielding core is not a busy one.
 *
 *   EVERY WORKER FOLDS INTO ITS OWN SINK. A file-scope sink shared by all
 *   workers is one cache line RMW'd once per swept line; on 2026-08-27 that
 *   put 34.1 M inserts/s on a control CHA and no gate fired. The sink lives
 *   in the worker struct, which is 64-byte aligned and therefore never shares
 *   a line with another worker's.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <immintrin.h>

#include "platform/plat_cpu.h"
#include "platform/plat_timer.h"

/* HI_LINE (64) and hi_mix64: the repo's splitmix64 step, reused rather than
 * copied for the fifth time. Nothing else from hi_chain is used, so this adds
 * no link dependency -- the two symbols it declares (hi_flush_opt,
 * hi_flush_init) are never referenced here. */
#include "../home_interference/hi_chain.h"

#include "gd_press.h"

/* ---- tunables ----------------------------------------------------------- */

/* One token = 8 lines = 512 B (plan §4). Small enough that the burst is
 * invisible next to a DRAM access, large enough that the deadline arithmetic
 * is not the inner loop's dominant cost. */
#define GD_PRESS_GROUP_DEF 8

/* Fixed-point fraction bits of the per-token tick count. The conversion
 * rounds ONCE, at arm, to within one q16 unit; the accumulation after that is
 * exact integer arithmetic. So the pacer's drift over a window of a million
 * tokens is under 1e6/65536 = 16 ticks, i.e. under 10 ns -- a rounding error
 * the achieved-rate column can never see. */
#define GD_PRESS_QBITS 16

/* Ceiling on one token's tick count, so the q16 offset accumulator cannot
 * overflow. 1.7e13 q16 ticks is ~0.11 s per token at 2.4 GHz -- a rate so low
 * that a formal rung could never ask for it -- and reaching UINT64_MAX from
 * there needs 2^20 tokens, i.e. days. */
#define GD_PRESS_TOK_Q_MAX (UINT64_MAX >> 20)

/* Ballast iterations between two loads of ctl->go. A dependent splitmix64
 * step measures 1.53 ns on this box, so 4096 of them is 6.3 us: short enough
 * that gd_press_end()'s 5 s budget never notices, long enough that the go
 * load is nowhere near the loop's critical path. */
#define GD_PRESS_BALLAST_BATCH 4096

/* Wall-clock ceiling on gd_press_end(). Same value as hi_interf_park(). */
#define GD_PRESS_PARK_TIMEOUT_S 5.0

/* ---- local wall clock (see file header, note (2)) ----------------------- */

static double gd_now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void gd_sleepf(double s)
{
    struct timespec ts = { (time_t)s, (long)((s - (double)(time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}

/* ---- control block and workers ------------------------------------------ */

/* One cache line per field. go is loaded by every worker on every token and
 * stop is loaded once per park iteration; sharing a line would put the two
 * into a ping-pong between the workers and the conductor. */
struct gd_press_ctl {
    volatile uint64_t go;      /* 1 = work; 0 = park                        */
    char pad0[64 - sizeof(uint64_t)];
    volatile uint64_t stop;    /* 1 = exit; ONLY read from the park spin    */
    char pad1[64 - sizeof(uint64_t)];
} __attribute__((aligned(64)));

struct gd_press_worker {
    struct gd_press_ctl *ctl;
    pthread_t            thr;
    int                  cpu;
    int                  tid;
    int                  pin_freq;        /* read once, before the first arm */

    /* Set by gd_press_arm() while the worker is parked; read by the worker
     * only after it observes go == 1, which the release fence in
     * gd_press_go() orders behind them. */
    volatile int         mode;            /* gd_press_mode_t                */
    /* The slice. The POINTER ITSELF is volatile (`* volatile`), not just its
     * target: the worker re-reads it once per window across a park spin, and
     * a compiler that is allowed to cache it in a register would run a second
     * window over the FIRST window's lines -- a wrap wearing another name. */
    volatile uint64_t ** volatile lines;  /* NULL in BALLAST, so a mis-set
                                           * mode faults instead of reading */
    volatile long        n;               /* slice length in lines          */
    volatile long        group;           /* lines per token                */
    volatile uint64_t    tok_q;           /* q16 ticks per token; 0 = unpaced*/
    volatile double      ticks_per_line;  /* what tok_q was derived from,
                                           * kept for the manifest/debug    */

    /* Per-window counters. Cleared by arm, stable once end() returned 0. */
    volatile long        cursor;          /* next slice entry to read       */
    volatile uint64_t    lines_done;
    volatile uint64_t    t0, t1;          /* TSC at window start / end      */
    volatile int         starved;         /* ran off the end of the slice   */

    /* Lifecycle flags. */
    volatile int         ready;           /* pinned and in the loop         */
    volatile int         parked;          /* sitting at the park spin       */
    volatile int         pin_err;         /* pin (or pin+ramp) failed       */

    /* THIS worker's sink -- see the file header. Every load the worker issues
     * is folded in here, and nowhere else. */
    volatile uint64_t    sink;
} __attribute__((aligned(64)));

struct gd_press {
    struct gd_press_ctl    *ctl;
    struct gd_press_worker *w;
    int                     nworker;
    int                     group;        /* resolved default               */
    int                     running;      /* threads exist (maybe partially)*/
};

/* ---- the inner loops ---------------------------------------------------- */

/* Issue @g INDEPENDENT loads from lines[@c .. @c+g-1] and fold them into
 * @sink.
 *
 * Four accumulators, not one: a single accumulator makes every load depend on
 * the previous add, which serialises the token into ONE outstanding miss at a
 * time and caps a worker at a line per memory round trip -- 64 B per ~100 ns,
 * ~0.6 GB/s, below several of the rungs the ladder asks for. The whole point
 * of a token bigger than one line is the memory-level parallelism inside it.
 * The tail loop handles a @group that is not a multiple of 4.
 *
 * The loads are volatile (gd_slice_t's lines are volatile uint64_t *), so no
 * compiler is allowed to drop, reorder or coalesce them; the sink exists to
 * keep the ARITHMETIC live, not the loads. */
static inline void gd_press_issue(volatile uint64_t **lines, long c, long g,
                                  volatile uint64_t *sink)
{
    uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0;
    long i = 0;

    for (; i + 4 <= g; i += 4) {
        a0 += *lines[c + i + 0];
        a1 += *lines[c + i + 1];
        a2 += *lines[c + i + 2];
        a3 += *lines[c + i + 3];
    }
    for (; i < g; i++)
        a0 += *lines[c + i];

    *sink += a0 + a1 + a2 + a3;
}

/* Hold the core busy without touching memory. Returns when go drops.
 *
 * The mixing chain is a dependent splitmix64 walk on a local: no load, no
 * store, no pause. @acc is folded into the worker's sink ONCE, on exit, so
 * the loop body is pure register work -- a per-iteration store would put an
 * L1 access in a loop whose entire purpose is that it has none. */
static void gd_press_ballast(struct gd_press_worker *w)
{
    struct gd_press_ctl *ctl = w->ctl;
    uint64_t s   = 0x9E3779B97F4A7C15ull * (uint64_t)(w->tid + 1);
    uint64_t acc = 0;

    while (ctl->go) {
        for (int i = 0; i < GD_PRESS_BALLAST_BATCH; i++)
            acc ^= hi_mix64(&s);
    }
    w->sink += acc;
}

/* One READ window. Returns 1 when the worker ran out of slice (the caller
 * must then run ballast for the rest of the window), 0 when go dropped. */
static int gd_press_read_window(struct gd_press_worker *w)
{
    struct gd_press_ctl *ctl   = w->ctl;
    volatile uint64_t  **lines = w->lines;
    const long           n     = w->n;
    const long           g     = w->group;
    const uint64_t       tok_q = w->tok_q;
    /* Debt allowance: exactly one token. Past this the epoch is rebased and
     * the missed bytes are simply lost -- see the file header. */
    const uint64_t       lag   = tok_q >> GD_PRESS_QBITS;

    uint64_t base  = __rdtsc();     /* pacing epoch for THIS worker */
    uint64_t off_q = 0;             /* q16 ticks after @base        */
    long     c     = 0;
    long     done  = 0;
    int      starved = 0;

    while (ctl->go) {
        /* A partial token is still a wrap risk in disguise: it would leave
         * the cursor mid-token and the next window would have to decide what
         * to do with the remainder. Running out is running out. */
        if (c + g > n) { starved = 1; break; }

        if (tok_q) {
            off_q += tok_q;
            uint64_t due = base + (off_q >> GD_PRESS_QBITS);
            uint64_t now = __rdtsc();
            if (now > due + lag) {
                base = now - (off_q >> GD_PRESS_QBITS);
                due  = now;
            }
            while (now < due) {
                /* Leave the spin the instant the conductor parks us: this is
                 * the one place a worker can sit for a whole token period,
                 * and gd_press_end() only waits 5 s. */
                if (!ctl->go) goto out;
                _mm_pause();
                now = __rdtsc();
            }
        }

        gd_press_issue(lines, c, g, &w->sink);
        c    += g;
        done += g;
    }
out:
    w->cursor     = c;
    w->lines_done = (uint64_t)done;
    if (starved) w->starved = 1;
    return starved;
}

/* Pin this worker. With pin_freq it must also ramp to its top P-state: an
 * un-ramped pressure worker delivers a different rate per core and the
 * placement arms stop being comparable (plat_cpu.h (a)). REMEMBER
 * plat_cpu_pin_and_ramp() returns 0 on FAILURE -- the convention is inverted
 * relative to plat_cpu_pin(). Without pin_freq (the unit-test path, where
 * cfg->cpus may not name a real cpu) a failure is ignored: that path measures
 * logic, not placement. Returns -1 if the caller should give up on the
 * thread. */
static int gd_press_worker_pin(struct gd_press_worker *w, int pin_freq)
{
    if (pin_freq) {
        if (plat_cpu_pin_and_ramp(w->cpu) == 0) {   /* 0 == pinning failed */
            w->pin_err = 1;
            w->parked  = 1;      /* so no waiter spins on a dead thread */
            w->ready   = 1;
            return -1;
        }
    } else {
        (void)plat_cpu_pin(w->cpu);
    }
    return 0;
}

static void *gd_press_fn(void *argp)
{
    struct gd_press_worker *w   = argp;
    struct gd_press_ctl    *ctl = w->ctl;

    if (gd_press_worker_pin(w, w->pin_freq) != 0) return NULL;
    w->ready = 1;

    for (;;) {
        /* Defensive second look at stop: the documented teardown drops go
         * first, so the park spin below always sees it. One load per window
         * makes "a worker misses stop" unreachable even if a future caller
         * sets stop on its own. */
        if (ctl->stop) break;
        while (!ctl->go) {
            w->parked = 1;
            if (ctl->stop) goto out;
            _mm_pause();
        }
        w->parked = 0;

        /* host_tsc_begin() and not __rdtsc(): the window's span is a reported
         * number (gd_press_ns feeds the achieved GB/s), so it gets the
         * serialising bracket, while the pacing clock inside the loop does
         * not. Two calls per window is nothing. */
        w->t0 = host_tsc_begin();
        if (w->mode == GD_PRESS_READ) {
            if (gd_press_read_window(w))
                gd_press_ballast(w);   /* starved: hold the core, do not wrap */
        } else {
            gd_press_ballast(w);
        }
        w->t1 = host_tsc_begin();
    }
out:
    w->parked = 1;
    return NULL;
}

/* ---- lifecycle ---------------------------------------------------------- */

static void gd_press_free(gd_press_t *p)
{
    if (!p) return;
    free(p->w);
    free(p->ctl);
    free(p);
}

/* Join every thread that was actually created. go BEFORE stop, always. */
static void gd_press_join(gd_press_t *p, int spawned)
{
    if (!p || !p->ctl) return;
    p->ctl->go   = 0;
    p->ctl->stop = 1;
    for (int i = 0; i < spawned; i++)
        pthread_join(p->w[i].thr, NULL);
    p->running = 0;
}

int gd_press_start(gd_press_t **out, const gd_press_cfg_t *cfg)
{
    if (!out) return -1;
    *out = NULL;
    if (!cfg || cfg->nworker <= 0 || !cfg->cpus || cfg->group < 0) {
        fprintf(stderr, "[gd_press] bad config\n");
        return -1;
    }

    gd_press_t *p = calloc(1, sizeof(*p));
    if (!p) return -1;
    p->nworker = cfg->nworker;
    p->group   = cfg->group ? cfg->group : GD_PRESS_GROUP_DEF;
    p->ctl     = aligned_alloc(64, sizeof(*p->ctl));
    p->w       = aligned_alloc(64, sizeof(*p->w) * (size_t)p->nworker);
    if (!p->ctl || !p->w) { gd_press_free(p); return -1; }
    memset(p->ctl, 0, sizeof(*p->ctl));
    memset(p->w,   0, sizeof(*p->w) * (size_t)p->nworker);

    int spawned = 0;
    for (int i = 0; i < p->nworker; i++) {
        p->w[i].ctl  = p->ctl;
        p->w[i].cpu  = cfg->cpus[i];   /* copied: cfg->cpus is borrowed and
                                        * need not outlive this call        */
        p->w[i].tid  = i;
        /* Copied, like the cpu id: the worker must not hold a pointer into
         * the caller's cfg, which is borrowed for the duration of this call
         * only. */
        p->w[i].pin_freq = cfg->pin_freq;
        if (pthread_create(&p->w[i].thr, NULL, gd_press_fn, &p->w[i]) != 0)
            break;
        spawned++;
    }
    p->running = 1;
    if (spawned != p->nworker) {
        fprintf(stderr, "[gd_press] pthread_create failed (%d/%d)\n",
                spawned, p->nworker);
        gd_press_join(p, spawned);
        gd_press_free(p);
        return -1;
    }

    /* Wait for every worker to finish pinning. Unbounded on purpose and
     * provably finite: the only work before ready=1 is plat_cpu_pin (a
     * syscall) or plat_cpu_ramp, which gives up after ~6 s. */
    for (int i = 0; i < p->nworker; i++)
        while (!p->w[i].ready) gd_sleepf(0.001);

    int bad = 0;
    for (int i = 0; i < p->nworker; i++)
        if (p->w[i].pin_err) {
            fprintf(stderr, "[gd_press] cpu %d: pin+ramp failed\n", p->w[i].cpu);
            bad = 1;
        }
    if (bad) {
        gd_press_join(p, spawned);
        gd_press_free(p);
        return -1;      /* nothing running, nothing allocated */
    }

    /* Prefetchers off, ON EACH WORKER'S OWN CPU, from the conductor: MSR
     * 0x1a4 is per physical core and plat_cpu_prefetch_off() addresses the
     * core by index, so it does not have to run on the core itself, and doing
     * it here keeps the restore table's ordering deterministic. A failure is
     * NOT fatal -- it means "not root", and the run's manifest records the
     * as-found 0x1a4 either way -- but it is loud, because a prefetching
     * pressure pool moves the bandwidth axis this experiment plots (CLAUDE.md,
     * the prefetcher convention). */
    if (cfg->prefetch_off) {
        for (int i = 0; i < p->nworker; i++)
            if (plat_cpu_prefetch_off(p->w[i].cpu) < 0)
                fprintf(stderr, "[gd_press] WARN cpu %d: prefetchers left ON\n",
                        p->w[i].cpu);
    }

    /* Only report ready once every worker is demonstrably AT the park spin:
     * gd_press_arm() refuses to configure a running worker, and a caller that
     * armed between "thread created" and "thread parked" would get that
     * refusal for no reason. */
    for (int i = 0; i < p->nworker; i++)
        while (!p->w[i].parked) gd_sleepf(0.001);

    *out = p;
    return 0;
}

int gd_press_arm(gd_press_t *p, const gd_slice_t *per_worker,
                 gd_press_mode_t mode, double target_bps)
{
    if (!p || !p->running) return -1;
    if (mode != GD_PRESS_READ && mode != GD_PRESS_BALLAST) return -1;

    for (int i = 0; i < p->nworker; i++)
        if (!p->w[i].parked) {
            fprintf(stderr, "[gd_press] arm: worker %d is not parked\n", i);
            return -1;
        }

    const long g = p->group;
    uint64_t tok_q = 0;
    double   tpl   = 0.0;

    if (mode == GD_PRESS_READ) {
        /* target_bps == 0 would be a window with no traffic AND no busy
         * cores, which is exactly the idle-neighbour turbo artifact the
         * ballast mode exists to prevent (plan §5). Refuse it by name rather
         * than silently deliver it. */
        if (target_bps == 0.0) {
            fprintf(stderr, "[gd_press] arm: target 0 in READ mode -- use "
                            "GD_PRESS_BALLAST for the matched-solo window\n");
            return -1;
        }
        if (!per_worker) return -1;
        for (int i = 0; i < p->nworker; i++)
            if (!per_worker[i].lines || per_worker[i].n < g) {
                fprintf(stderr, "[gd_press] arm: worker %d slice is %ld lines, "
                                "below one %ld-line token\n",
                        i, per_worker[i].n, g);
                return -1;
            }

        if (target_bps > 0.0) {
            double tpn = host_timer_tsc_per_ns();
            if (tpn <= 0.0) {
                /* Without a calibration the pacer would run at whatever ratio
                 * we guessed, so every rung's x would be wrong by that factor
                 * and nothing would say so. */
                fprintf(stderr, "[gd_press] arm: host_timer_calibrate() has "
                                "not run; cannot pace\n");
                return -1;
            }
            double per_worker_bps = target_bps / (double)p->nworker;
            tpl = tpn * 1e9 * (double)HI_LINE / per_worker_bps;
            double q = tpl * (double)g * (double)(1u << GD_PRESS_QBITS);
            if (q < 1.0) q = 1.0;   /* a token of 0 ticks reads as UNPACED   */
            if (q > (double)GD_PRESS_TOK_Q_MAX) q = (double)GD_PRESS_TOK_Q_MAX;
            tok_q = (uint64_t)q;
        }
        /* target_bps < 0: unpaced, tok_q stays 0. */
    }

    for (int i = 0; i < p->nworker; i++) {
        struct gd_press_worker *w = &p->w[i];
        w->mode           = (int)mode;
        w->group          = g;
        w->tok_q          = tok_q;
        w->ticks_per_line = tpl;
        if (mode == GD_PRESS_READ) {
            w->lines = per_worker[i].lines;
            w->n     = per_worker[i].n;
        } else {
            /* BALLAST ignores the slice; NULL it so a mis-set mode faults
             * instead of reading a stale window's lines. */
            w->lines = NULL;
            w->n     = 0;
        }
        w->cursor     = 0;
        w->lines_done = 0;
        w->t0         = 0;
        w->t1         = 0;
        w->starved    = 0;
    }
    return 0;
}

void gd_press_go(gd_press_t *p)
{
    if (!p || !p->running) return;
    /* Every field arm() wrote must be visible before go is: a worker that
     * sees go == 1 with a stale slice pointer would read the previous
     * window's lines, which is a wrap under another name. */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p->ctl->go = 1;
}

int gd_press_end(gd_press_t *p)
{
    if (!p || !p->running) return 0;
    /* go ONLY. stop here would race the workers into exiting mid-window and
     * the counters would never settle (gd_press.h, the teardown invariant). */
    p->ctl->go = 0;

    double t0 = gd_now_s();
    for (;;) {
        int all = 1;
        for (int i = 0; i < p->nworker; i++)
            if (!p->w[i].parked) { all = 0; break; }
        if (all) {
            /* Pairs with the workers' stores to parked/lines_done/t1. */
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            return 0;
        }
        if (gd_now_s() - t0 > GD_PRESS_PARK_TIMEOUT_S) {
            fprintf(stderr, "[gd_press] park timeout: counters are suspect\n");
            return -1;
        }
        gd_sleepf(0.001);
    }
}

/* ---- counters ----------------------------------------------------------- */

uint64_t gd_press_lines(const gd_press_t *p)
{
    uint64_t n = 0;
    if (!p || !p->running) return 0;
    for (int i = 0; i < p->nworker; i++)
        n += p->w[i].lines_done;
    return n;
}

uint64_t gd_press_bytes(const gd_press_t *p)
{
    return gd_press_lines(p) * HI_LINE;
}

uint64_t gd_press_ns(const gd_press_t *p)
{
    uint64_t best = 0;
    if (!p || !p->running) return 0;
    /* The MAXIMUM span, not the mean: the window is over when its last worker
     * stopped, and dividing the pool's bytes by a shorter span would report a
     * rate the machine never sustained. A worker that never ran (t1 <= t0)
     * contributes nothing. */
    for (int i = 0; i < p->nworker; i++) {
        uint64_t t0 = p->w[i].t0, t1 = p->w[i].t1;
        if (t1 > t0 && t1 - t0 > best) best = t1 - t0;
    }
    return host_tsc_to_ns(best);
}

int gd_press_starved(const gd_press_t *p)
{
    if (!p || !p->running) return 0;
    for (int i = 0; i < p->nworker; i++)
        if (p->w[i].starved) return 1;
    return 0;
}

int gd_press_pin_err(const gd_press_t *p)
{
    if (!p || !p->running) return 0;
    for (int i = 0; i < p->nworker; i++)
        if (p->w[i].pin_err) return 1;
    return 0;
}

void gd_press_quit(gd_press_t *p)
{
    if (!p) return;
    if (p->running)
        gd_press_join(p, p->nworker);   /* go = 0, then stop = 1, then join */
    gd_press_free(p);
}
