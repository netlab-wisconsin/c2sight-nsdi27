/**
 * File: src/experiments/cha_imc_bottleneck/gd_pool.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The address pool declared in gd_pool.h. Design spec:
 *   doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §3.1; execution plan:
 *   doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md §2, §7.
 *
 *   WHAT THIS FILE DOES, IN ORDER. Allocate one hugepage arena; for every
 *   physical window in it, re-establish BOTH address predicates ON THE
 *   MACHINE (hammer the slice map's base, classify the imc model's seed, then
 *   verify both against fresh lines); enumerate every surviving 64 B line into
 *   one of four (CHA, imc_box) buckets; balance, shuffle and split them into
 *   the five lists the cell body hands to the probe and the pressure pool.
 *
 *   THE THREE PLACES A LINE CAN BE REFUSED, and why none of them is a guess:
 *
 *     1. THE WINDOW. plat_addr_cha_probe() is hammered at the window base and
 *        again on --cha-check random lines; the ipm_class host classifier is
 *        run on one seed and on >= 16 shadow lines. A window that fails any of
 *        those is dropped WHOLE (ds §3.1) and keeps a row in
 *        raw/pool_windows.csv saying so. Dropping the window rather than the
 *        line matters: a base_cha hammer that came back -1, or one shadow that
 *        landed on the wrong controller, is evidence about the MODEL in that
 *        window, and the model is what every other line of the window was
 *        going to be labelled by.
 *     2. THE LINE. plat_addr_cha_of() returns -1 for an address its low delta
 *        table cannot answer for, and gd_map_box_of() returns -1 before a seed
 *        is set. Both are counted (gd_pool_skipped_cha / _imc) and the line is
 *        DROPPED. A large skip count is a real finding about the map, not a
 *        reason to fall back to PA[7:6] or to any other stride: ds §3.1 is
 *        explicit that 64 B is the enumeration granularity and NOT the
 *        controller stride.
 *     3. THE SEED AND THE SHADOWS. The classifier read those lines thousands
 *        of times, so they are not cold and ds §3.1 excludes them from every
 *        list permanently. They are marked in a per-arena bitmap before the
 *        enumeration starts, so no list can contain one by construction.
 *
 *   WHY THE WINDOW MAP IS COPIED AND REBASED BY HAND. plat_addr_map_rebase()
 *   is the supported way to move a map to another 1 GiB page, and it is NOT
 *   usable here: the archived map
 *   (log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt) has delta[]
 *   for PA[29:6] and NO high table -- c0 is unfitted -- so rebase() refuses.
 *   The sequence that works is the one the mapping experiment used
 *   (src/experiments/imc_pa_mapping/imc_pa_map_probe.c, the "one hammer per
 *   window" loop): copy the map, set base_pa to the window base, and MEASURE
 *   base_cha with a hammer. Carrying the low table across windows is licensed
 *   by cha_hash_verify 2026-08-22 (one XOR table over PA[37:6], residual 0
 *   over 245 windows) -- and the --cha-check cross-check in each window is
 *   what keeps that licence honest instead of assumed.
 *
 *   WHY THE SHUTTER IS OPENED AND CLOSED BY HAND. MSR 0x2ff0 bit 0 gates the
 *   perf uncore_imc / uncore_m2m boxes exactly as it gates the CHA MSR
 *   counters (plat_pmon_imc.h, GLOBAL FREEZE GOTCHA). plat_addr_cha_probe()
 *   leaves the shutter CLOSED when it returns, so the ipm_class classifier
 *   that runs next in the same window would read four boxes of zeros and
 *   label nothing. Every window therefore opens the shutter around its
 *   classification block and closes it again, and gd_pool_build() returns with
 *   it closed, as its contract says.
 *
 *   GENERATIONS, NOT FRESH PHYSICAL PAGES (plan §2). hugetlb hands the same
 *   PFNs back after a free, so a per-cell fresh pool is not constructible on
 *   this rig. Each bucket is a shuffled ring with a cursor instead: slices
 *   inside one generation are disjoint, and a wrap re-shuffles, bumps the
 *   generation and raises gd_pool_recycled(). Coldness comes from
 *   gd_pool_flush_slice(), which is what ds §3.2 asks for anyway.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "gd_pool.h"

#include <immintrin.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"

#include "../home_interference/hi_chain.h"   /* hi_flush_init, hi_mix64 */
#include "../home_interference/hi_flush.h"   /* hi_flush_line           */
#include "../imc_pa_mapping/ipm_class.h"     /* the HOST classifier     */
#include "../imc_pa_mapping/ipm_vector.h"    /* dominant / purity       */

#define GD_LINE            64ull

/* Sparse pre-touch of a window, then a drain, exactly as the mapping probe
 * does it: a hammer that runs inside a fresh window's writeback storm reads
 * noise instead of a slice. One store per 2 MiB faults nothing (plat_buf_alloc
 * already prefaulted every page) -- it is there to give the drain something
 * to finish. */
#define GD_TOUCH_STRIDE    (2ull << 20)
#define GD_DRAIN_NS        5000000ull

/* plat_addr_cha_probe() returns -1 when no slice dominates, which on a quiet
 * machine is rare but not impossible; the mapping probe retries three times
 * before giving up on a window and so do we. */
#define GD_HAMMER_TRIES    3

/* ds §3.1: "每个 window 至少分类 16 条 shadow line". A caller asking for
 * fewer does not get fewer -- this is the floor, not a default. */
#define GD_SHADOW_FLOOR    16

/* Drain between the classifier's WORK and IDLE halves. 200 us is the mapping
 * probe's default (--settle-us, imc_pa_map_probe.c). */
#define GD_CLASS_SETTLE_US 200

/* Bucket index inside gd_pool_t.b[]. The four placements keep their gd_loc_t
 * value so b[loc] needs no translation; the probe list lives one past them,
 * which is exactly what gd_pool_list_lines(p, GD_LOC_N) means. */
#define GD_BK_PROBE        GD_LOC_N
#define GD_BK_N            (GD_LOC_N + 1)

/* ------------------------------------------------------------------ types -- */

typedef struct {
    volatile uint64_t **line;
    long                cap;      /* allocated entries                       */
    long                n;        /* entries in the ring                     */
    long                cursor;   /* next entry a take hands out             */
    int                 generation;
    uint64_t            seed;     /* permutation stream state                */
} gd_bucket_t;

/* Per-window state the public gd_window_t does not carry: the two rebased
 * predicates and the chunk they belong to. */
typedef struct {
    const plat_chunk_t *ck;
    plat_addr_map_t     map;      /* archived low table + hammered base_cha  */
    gd_map_t            imc;      /* ds term set + this window's seed        */
    int                 keep;
} gd_wpriv_t;

struct gd_pool {
    plat_buf_t     arena;
    gd_pool_cfg_t  cfg;           /* copy; .y is replaced by the owned set   */
    gd_cha_set_t   y;
    int            yidx[PLAT_CHA_MAX];   /* cha -> index in y, else -1       */

    plat_chunk_t  *wchunk;        /* the arena split at 1 GiB map windows    */
    gd_window_t   *win;
    gd_wpriv_t    *wp;
    int            nwin_seen;
    int            nwin_keep;

    gd_bucket_t    b[GD_BK_N];

    uint64_t      *excl;          /* one bit per arena line: never enumerate */
    long           nline;         /* arena lines == bits in @excl            */

    long           skipped_cha, skipped_imc;
    unsigned       gates;
    int            generation, recycled;
    uint64_t       window_set_id;

    /* live only for the duration of gd_pool_build() */
    plat_imc_t    *imc;
    plat_imc_t    *m2m;
};

/* ------------------------------------------------------------- small bits -- */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void spin_ns(uint64_t ns)
{
    uint64_t t0 = now_ns();
    while (now_ns() - t0 < ns) _mm_pause();
}

/* FNV-1a 64, fed one byte at a time in explicit little-endian order so a slice
 * id is reproducible from the manifest on any machine. */
static uint64_t fnv1a_u64(uint64_t h, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        h ^= (uint64_t)((v >> (8 * i)) & 0xffu);
        h *= 1099511628211ULL;
    }
    return h;
}
#define FNV_BASIS 14695981039346656037ULL

static uint64_t slice_id(int bucket, long offset, long n, int generation)
{
    uint64_t h = FNV_BASIS;
    h = fnv1a_u64(h, (uint64_t)bucket);
    h = fnv1a_u64(h, (uint64_t)offset);
    h = fnv1a_u64(h, (uint64_t)n);
    h = fnv1a_u64(h, (uint64_t)generation);
    return h;
}

/* Seeded Fisher-Yates over a pointer array. hi_mix64() is the repo's
 * splitmix64 (hi_chain.h) -- the same generator the chase builders use, so a
 * pool permutation and a chain permutation are reproducible from one seed
 * vocabulary. */
static void shuffle_ptrs(volatile uint64_t **a, long n, uint64_t seed)
{
    uint64_t s = seed;
    for (long i = n - 1; i > 0; i--) {
        uint64_t j = hi_mix64(&s) % (uint64_t)(i + 1);
        volatile uint64_t *t = a[i];
        a[i] = a[(long)j];
        a[(long)j] = t;
    }
}

static void bm_set(uint64_t *bm, long bit)   { bm[bit >> 6] |= 1ull << (bit & 63); }
static int  bm_get(const uint64_t *bm, long bit)
{
    return (bm[bit >> 6] >> (bit & 63)) & 1ull;
}

/* Arena-relative line index of a VA. The arena is ONE mapping, so this is
 * total over every chunk and is what both the exclusion bitmap and the
 * disjointness check are indexed by. */
static long line_idx(const gd_pool_t *p, const volatile uint64_t *va)
{
    return (long)(((const char *)va - (const char *)p->arena.base) / (long)GD_LINE);
}

static void say(char *why, size_t nwhy, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void say(char *why, size_t nwhy, const char *fmt, ...)
{
    if (!why || nwhy == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, nwhy, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------- classifier -- */

/*
 * Classify ONE line with the host actor and return its uncore_imc_N box id, or
 * -1 when the window did not earn a label.
 *
 * The retry is ds §5.2's: a cell below the purity bar is re-run ONCE with
 * double the ops, and if it still fails it gets NO label. Nothing here ever
 * picks a winner anyway -- purity is an input threshold, not a result.
 *
 * PRECONDITION: the PMON shutter must be OPEN (see the file header) and the
 * caller must be pinned to cfg->class_cpu with its prefetchers off.
 */
static int classify_pa(gd_pool_t *p, const plat_chunk_t *ck, uint64_t pa,
                       double *purity_out)
{
    ipm_class_t c = {
        .actor     = IPM_ACT_HOST,
        .tg        = NULL,          /* host-only: this experiment never opens
                                     * the BAR and never drives the FPGA      */
        .dev_hint  = 0,
        .ops       = p->cfg.class_ops,
        .host_cpu  = p->cfg.class_cpu,
        .imc       = p->imc,
        .m2m       = p->m2m,
        .settle_us = GD_CLASS_SETTLE_US,
    };
    volatile uint64_t *va =
        (volatile uint64_t *)((char *)ck->virt + (size_t)(pa - ck->phys));

    double purity = 0.0;
    int    box    = -1;

    for (int attempt = 0; attempt < 2; attempt++) {
        ipm_cell_t cell;
        if (attempt == 1) c.ops = p->cfg.class_ops * 2;
        if (ipm_class_run(&c, va, pa, &cell) != 0) { purity = 0.0; break; }
        purity = ipm_vec_purity(&cell.vec);
        unsigned g = ipm_vec_gates(&cell.vec, cell.completed_ops,
                                   p->cfg.purity_min);
        if (g & (IPM_G_SIGNAL | IPM_G_PURITY)) continue;
        int slot = ipm_vec_dominant(&cell.vec, NULL, NULL);
        if (slot < 0) continue;
        /* A handle SLOT is not a box: plat_imc_box_id() is the only mapping
         * from "the n-th box this handle opened" to uncore_imc_N, and every
         * placement decision downstream is written in box labels (ds §2). */
        box = plat_imc_box_id(p->imc, slot);
        break;
    }
    if (purity_out) *purity_out = purity;
    return box;
}

/* ---------------------------------------------------------------- windows -- */

/* Verify ONE chunk and, when it survives, leave its two predicates in @wp.
 * Returns 1 to keep the window, 0 to drop it; @w is filled either way because
 * a dropped window still owes raw/pool_windows.csv a row. */
/* The map window: how much address space ONE hammered base_cha and ONE
 * classified imc seed are allowed to answer for.
 *
 * The archived PA->CHA map (log/addr_map/nail_mnode3_final_20260822_034525)
 * carries the low delta table for PA[29:6] and NO high table, so
 * plat_addr_cha_of() refuses every PA outside the 1 GiB window its base_pa
 * names. plat_buf_alloc happily MERGES physically adjacent hugepages into one
 * chunk, and a merged chunk that spans two gigabytes therefore has its whole
 * second half refused. Measured 2026-08-27: a 2048 MiB arena of two 1 GiB
 * pages came back as ONE 2 GiB chunk, and 16777205 lines -- exactly the second
 * gigabyte -- were counted as skipped_cha while the five lists came out the
 * size a 1 GiB arena would give. Splitting at the boundary is not a
 * workaround: one hammered base and one classified seed PER GIGABYTE is what
 * ds §3.1 asks for, and it is what makes the arena size mean what it says. */
#define GD_MAP_WIN_BYTES (1ull << 30)

static size_t split_windows(const plat_buf_t *a, plat_chunk_t *out, size_t max)
{
    size_t n = 0;
    for (size_t i = 0; i < a->nchunks; i++) {
        const plat_chunk_t *ck = &a->chunks[i];
        size_t off = 0;
        while (off < ck->bytes) {
            uint64_t pa   = ck->phys + (uint64_t)off;
            uint64_t next = (pa + GD_MAP_WIN_BYTES) & ~(GD_MAP_WIN_BYTES - 1);
            size_t   len  = (size_t)(next - pa);
            if (len > ck->bytes - off) len = ck->bytes - off;
            if (out) {
                if (n >= max) return n;
                out[n].virt  = (char *)ck->virt + off;
                out[n].phys  = pa;
                out[n].bytes = len;
            }
            n++;
            off += len;
        }
    }
    return n;
}

static int verify_window(gd_pool_t *p, plat_cha_t *cha, int wid,
                         const plat_chunk_t *ck, gd_window_t *w, gd_wpriv_t *wp)
{
    const gd_pool_cfg_t *cfg = &p->cfg;

    memset(w, 0, sizeof(*w));
    w->window_id  = wid;
    w->page_kind  = p->arena.page;
    w->base_pa    = ck->phys;
    w->base_cha   = -1;
    w->seed_box   = -1;
    /* -1 is the "no shadow was ever classified" marker: a window dropped at
     * the hammer never reaches the shadow loop, and writing 1.0000 for it
     * would read as a perfect verification in raw/pool_windows.csv. */
    w->shadow_purity_min = -1.0;
    wp->ck   = ck;
    wp->keep = 0;

    /* (a) sparse touch + drain -- see GD_TOUCH_STRIDE. */
    for (size_t off = 0; off < ck->bytes; off += (size_t)GD_TOUCH_STRIDE)
        *(volatile uint64_t *)((char *)ck->virt + off) = (uint64_t)off;
    _mm_mfence();
    spin_ns(GD_DRAIN_NS);

    /* (b) the base_cha hammer. */
    int64_t hit = 0, runner = 0;
    for (int a = 0; a < GD_HAMMER_TRIES && w->base_cha < 0; a++)
        w->base_cha = plat_addr_cha_probe(cha, cfg->home_sock, 0,
                                          (volatile uint64_t *)ck->virt,
                                          cfg->hammer_k, &hit, &runner);
    if (w->base_cha < 0) {
        /* No slice dominated in three tries. The map cannot be moved onto this
         * window at all, so nothing in it is labelled. */
        w->gate_flags |= GD_G_MAP_EPOCH;
        return 0;
    }

    /* (c) the window map: archived low table, measured base. */
    wp->map          = *cfg->map_ref;
    wp->map.base_pa  = ck->phys;
    wp->map.base_cha = w->base_cha;

    /* (d) G_MAP_EPOCH cross-check: predicted vs hammered, on fresh lines.
     *
     * A hammer that returns -1 is NOT counted as a disagreement -- it is a
     * measurement that did not localize, and calling it a mismatch would fail
     * windows for being noisy rather than for being mismapped. Only a
     * localized slice that differs from the prediction is a bad. */
    uint64_t rng = cfg->seed ^ ((uint64_t)wid << 32) ^ 0x9e3779b97f4a7c15ull;
    uint64_t lines = (uint64_t)(ck->bytes / GD_LINE);
    for (int k = 0; k < cfg->cha_check; k++) {
        uint64_t off = (hi_mix64(&rng) % lines) * GD_LINE;
        uint64_t pa  = ck->phys + off;
        int pred = plat_addr_cha_of(&wp->map, pa);
        if (pred < 0) continue;             /* the map declines: not a mismatch */
        int meas = plat_addr_cha_probe(cha, cfg->home_sock, 0,
                                       (volatile uint64_t *)((char *)ck->virt + off),
                                       cfg->hammer_k, NULL, NULL);
        if (meas < 0) continue;
        w->cha_check_n++;
        if (meas != pred) w->cha_check_bad++;
    }
    if (w->cha_check_bad > 0) {
        w->gate_flags |= GD_G_MAP_EPOCH;
        return 0;
    }

    /* The classifier reads perf uncore boxes, which the CHA shutter gates. */
    plat_cha_shutter(cha, 0);

    /* (e) the imc seed. The middle of the window, far from the base line the
     * hammer just pounded, so the seed is not measured on a line whose cache
     * and DRAM state the previous step just shaped. */
    uint64_t seed_pa = ck->phys + ((ck->bytes / 2) & ~(GD_LINE - 1));
    w->seed_pa  = seed_pa;
    w->seed_box = classify_pa(p, ck, seed_pa, &w->seed_purity);

    int ok = (w->seed_box >= 0 && w->seed_purity >= cfg->purity_min);
    wp->imc = cfg->imc;
    if (ok && gd_map_set_seed(&wp->imc, seed_pa, w->seed_box) != 0) {
        /* An odd box while the term set has no bit-0 terms: this rig's model
         * cannot produce that label, so the model is wrong here rather than
         * the line being interesting (gd_map.h). */
        ok = 0;
    }

    /* (f) shadow verification. Every shadow is classified even after the first
     * failure: the window is already lost, but shadow_bad is the number that
     * says whether the model missed ONE line or the whole window, and that
     * distinction is what a later mapping epoch would be re-fitted from. */
    long want = cfg->shadow_min > GD_SHADOW_FLOOR ? cfg->shadow_min
                                                  : GD_SHADOW_FLOOR;
    uint64_t *pas = calloc((size_t)want, sizeof(*pas));
    long got = 0;
    if (ok && !pas) ok = 0;
    if (ok) {
        got = gd_map_shadow_pick(ck->phys, (uint64_t)ck->bytes, seed_pa,
                                 want, cfg->seed ^ (uint64_t)wid, pas);
        if (got < GD_SHADOW_FLOOR) {
            /* Too small a window to exercise the model at both parities of
             * every flippable term. ds §3.1 has no weaker form of this. */
            ok = 0;
        } else {
            for (long i = 0; i < got; i++) {
                double pur = 0.0;
                int obs  = classify_pa(p, ck, pas[i], &pur);
                int pred = gd_map_box_of(&wp->imc, pas[i]);
                w->shadow_n++;
                if (w->shadow_purity_min < 0.0 || pur < w->shadow_purity_min)
                    w->shadow_purity_min = pur;
                if (obs < 0 || pred < 0 || obs != pred || pur < cfg->purity_min)
                    w->shadow_bad++;
            }
            if (w->shadow_bad > 0) ok = 0;
        }
    }

    plat_cha_shutter(cha, 1);

    /* (h) the classifier has read the seed and every shadow thousands of
     * times. They are warm, and ds §3.1 excludes them from every list
     * permanently -- marking them here is what makes that structural rather
     * than a filter someone has to remember to apply. The SAME @pas array the
     * verification used is marked; re-deriving the list from a second
     * gd_map_shadow_pick() call would make the exclusion depend on that
     * function staying deterministic, which is not a property this file should
     * have to rely on. */
    if (ok) {
        bm_set(p->excl, line_idx(p, (const volatile uint64_t *)
                                 ((const char *)ck->virt + (seed_pa - ck->phys))));
        for (long i = 0; i < got; i++)
            bm_set(p->excl, line_idx(p, (const volatile uint64_t *)
                   ((const char *)ck->virt + (pas[i] - ck->phys))));
    }
    free(pas);

    if (!ok) {
        w->gate_flags |= GD_G_IMC_MODEL;
        return 0;
    }
    wp->keep = 1;
    return 1;
}

/* -------------------------------------------------------------- enumerate -- */

/* One pass over every line of every kept window. Pass 0 counts, pass 1 fills.
 *
 * WHY TWO PASSES AND NOT A CACHED LABEL. Labelling a 2 GiB arena costs one
 * plat_addr_cha_of() per line -- a 24-iteration XOR loop, roughly a second per
 * pass -- and caching the label would cost 33 MB of side table for the same
 * answer. The second pass is the cheaper of the two, and it keeps the labelling
 * rule in exactly one place. */
typedef struct {
    int      pass;
    long     n_xm, n_sd;                 /* counts, then fill cursors        */
    long    *c_ds, *c_dd;                /* per-Y counts, then reservoir seen */
    volatile uint64_t **xm, **sd, **ds, **dd;
    long     q;                          /* per-Y quota for DS and DD        */
    uint64_t rng;
} gd_scan_t;

/* Reservoir sampling (algorithm R) of @q entries out of a stream whose length
 * is not known when the array is sized.
 *
 * WHY NOT "THE FIRST q". The balance step keeps q lines from each companion
 * CHA; taking the first q in address order would make DS and DD the LOW end of
 * every CHA's candidate range, which is a systematic bias in exactly the bits
 * the imc model is built from. A uniform sample is free here. */
static void reservoir_put(volatile uint64_t **slot, long q, long *seen,
                          volatile uint64_t *va, uint64_t *rng)
{
    long k = (*seen)++;
    if (k < q) { slot[k] = va; return; }
    uint64_t j = hi_mix64(rng) % (uint64_t)(k + 1);
    if ((long)j < q) slot[(long)j] = va;
}

static void scan_pass(gd_pool_t *p, gd_scan_t *s)
{
    const gd_pool_cfg_t *cfg = &p->cfg;

    for (int i = 0; i < p->nwin_seen; i++) {
        if (!p->wp[i].keep) continue;
        const plat_chunk_t *ck = p->wp[i].ck;
        const plat_addr_map_t *map = &p->wp[i].map;
        const gd_map_t *imc = &p->wp[i].imc;

        for (size_t off = 0; off + GD_LINE <= ck->bytes; off += (size_t)GD_LINE) {
            volatile uint64_t *va = (volatile uint64_t *)((char *)ck->virt + off);
            uint64_t pa = ck->phys + off;

            if (bm_get(p->excl, line_idx(p, va))) continue;

            /* split_windows() keeps every window inside ONE 1 GiB map
             * window, so a -1 here is a PA whose low delta the map never
             * measured, not a boundary crossing. Either way it is a SKIP,
             * counted and reported, never a guess. A large skipped_cha now
             * means the map itself is short, and is worth chasing. */
            int cha = plat_addr_cha_of(map, pa);
            if (cha < 0) { if (!s->pass) p->skipped_cha++; continue; }
            int box = gd_map_box_of(imc, pa);
            if (box < 0)  { if (!s->pass) p->skipped_imc++; continue; }

            if (cha == cfg->cha_x) {
                if (box == cfg->box_m) {
                    if (!s->pass) s->n_xm++;
                    else          s->xm[s->n_xm++] = va;
                } else if (box == cfg->box_d) {
                    if (!s->pass) s->n_sd++;
                    else          s->sd[s->n_sd++] = va;
                }
                continue;
            }
            int yi = (cha < PLAT_CHA_MAX) ? p->yidx[cha] : -1;
            /* q == 0 means the balance found a companion with no candidates on
             * one of the two boxes, so DS and DD are both empty and there is
             * no array to sample into. */
            if (yi < 0 || (s->pass && s->q == 0)) continue;
            if (box == cfg->box_m) {
                if (!s->pass) s->c_ds[yi]++;
                else reservoir_put(s->ds + (long)yi * s->q, s->q,
                                   &s->c_ds[yi], va, &s->rng);
            } else if (box == cfg->box_d) {
                if (!s->pass) s->c_dd[yi]++;
                else reservoir_put(s->dd + (long)yi * s->q, s->q,
                                   &s->c_dd[yi], va, &s->rng);
            }
        }
    }
}

static int enumerate(gd_pool_t *p, char *why, size_t nwhy)
{
    gd_scan_t s;
    memset(&s, 0, sizeof(s));
    int ny = p->y.n;

    s.c_ds = calloc((size_t)(ny > 0 ? ny : 1), sizeof(long));
    s.c_dd = calloc((size_t)(ny > 0 ? ny : 1), sizeof(long));
    if (!s.c_ds || !s.c_dd) {
        say(why, nwhy, "out of memory sizing the companion-CHA counts");
        free(s.c_ds); free(s.c_dd);
        return -1;
    }

    s.pass = 0;
    scan_pass(p, &s);

    /* ds §3.1: DS and DD get the SAME per-CHA quota, so the spread weights are
     * uniform BY CONSTRUCTION and the two `diff CHA` arms differ only in the
     * controller they aim at. q is the binding minimum over both lists and
     * every member of Y -- one starved companion shortens both lists rather
     * than tilting one of them. */
    long q = 0;
    if (ny > 0) {
        q = s.c_ds[0] < s.c_dd[0] ? s.c_ds[0] : s.c_dd[0];
        for (int i = 1; i < ny; i++) {
            long m = s.c_ds[i] < s.c_dd[i] ? s.c_ds[i] : s.c_dd[i];
            if (m < q) q = m;
        }
    }
    s.q = q;

    long n_xm = s.n_xm, n_sd = s.n_sd;
    long n_ds = q * (long)ny;

    volatile uint64_t **xm = NULL;
    xm    = n_xm ? calloc((size_t)n_xm, sizeof(*xm)) : NULL;
    s.sd  = n_sd ? calloc((size_t)n_sd, sizeof(*s.sd)) : NULL;
    s.ds  = n_ds ? calloc((size_t)n_ds, sizeof(*s.ds)) : NULL;
    s.dd  = n_ds ? calloc((size_t)n_ds, sizeof(*s.dd)) : NULL;
    if ((n_xm && !xm) || (n_sd && !s.sd) || (n_ds && (!s.ds || !s.dd))) {
        say(why, nwhy, "out of memory for %ld + %ld + 2 x %ld line pointers",
            n_xm, n_sd, n_ds);
        free(xm); free(s.sd); free(s.ds); free(s.dd);
        free(s.c_ds); free(s.c_dd);
        return -1;
    }

    s.xm = xm;
    s.pass  = 1;
    s.n_xm  = 0;
    s.n_sd  = 0;
    s.rng   = p->cfg.seed ^ 0x5851f42d4c957f2dull;
    memset(s.c_ds, 0, (size_t)(ny > 0 ? ny : 1) * sizeof(long));
    memset(s.c_dd, 0, (size_t)(ny > 0 ? ny : 1) * sizeof(long));
    scan_pass(p, &s);
    free(s.c_ds);
    free(s.c_dd);

    /* Shuffles. DS and DD share ONE permutation seed and are laid out
     * CHA-major with the same quota, so entry i of DS and entry i of DD come
     * from the same (companion CHA, slot) position -- the pairing ds §3.1 asks
     * for, kept through the shuffle instead of after it.
     *
     * THE PAIRING IS AN OPENING CONDITION, NOT AN INVARIANT. The two rings
     * wrap independently, so after either of them has recycled the two
     * permutations are no longer the same one. That is the same limit plan §2
     * already records for pool freshness, and gd_pool_recycled() is the flag
     * that says a run has reached it. */
    uint64_t run_seed = p->cfg.seed;
    p->b[GD_SS].seed       = fnv1a_u64(run_seed, 1);
    p->b[GD_SD].seed       = fnv1a_u64(run_seed, 2);
    p->b[GD_DS].seed       = fnv1a_u64(run_seed, 3);
    p->b[GD_DD].seed       = fnv1a_u64(run_seed, 3);  /* same stream as DS   */
    p->b[GD_BK_PROBE].seed = fnv1a_u64(run_seed, 4);

    shuffle_ptrs(xm,   n_xm, p->b[GD_SS].seed);
    shuffle_ptrs(s.sd, n_sd, p->b[GD_SD].seed);
    shuffle_ptrs(s.ds, n_ds, p->b[GD_DS].seed);
    shuffle_ptrs(s.dd, n_ds, p->b[GD_DD].seed);

    /* The (X, M) bucket is the only one two lists are cut from, and they are
     * disjoint by construction: a prefix and its complement of one shuffled
     * array. */
    long reserve = p->cfg.probe_reserve > 0 ? p->cfg.probe_reserve : n_xm / 8;
    /* A reserve larger than the bucket is CLAMPED, not refused: the pool's
     * contract is that a caller checks every list it means to use, and a short
     * probe list with an empty SS is a topology/arena-size answer the caller
     * has to see, not a build error that hides which of the two ran out. */
    if (reserve > n_xm) reserve = n_xm;
    long n_ss = n_xm - reserve;

    p->b[GD_BK_PROBE].line = reserve ? calloc((size_t)reserve, sizeof(*xm)) : NULL;
    p->b[GD_SS].line       = n_ss    ? calloc((size_t)n_ss,    sizeof(*xm)) : NULL;
    if ((reserve && !p->b[GD_BK_PROBE].line) || (n_ss && !p->b[GD_SS].line)) {
        say(why, nwhy, "out of memory splitting the (X, M) bucket");
        free(xm); free(s.sd); free(s.ds); free(s.dd);
        return -1;
    }
    if (reserve)
        memcpy(p->b[GD_BK_PROBE].line, xm, (size_t)reserve * sizeof(*xm));
    if (n_ss)
        memcpy(p->b[GD_SS].line, xm + reserve, (size_t)n_ss * sizeof(*xm));
    free(xm);

    p->b[GD_BK_PROBE].n = p->b[GD_BK_PROBE].cap = reserve;
    p->b[GD_SS].n       = p->b[GD_SS].cap       = n_ss;
    p->b[GD_SD].line    = s.sd;
    p->b[GD_SD].n       = p->b[GD_SD].cap       = n_sd;
    p->b[GD_DS].line    = s.ds;
    p->b[GD_DS].n       = p->b[GD_DS].cap       = n_ds;
    p->b[GD_DD].line    = s.dd;
    p->b[GD_DD].n       = p->b[GD_DD].cap       = n_ds;
    return 0;
}

/* ---------------------------------------------------- disjointness + books -- */

/* The five lists must share no VA. A bitmap over arena line indices answers it
 * in one linear pass; the O(n^2) form ipm_pool_overlap() uses is right for the
 * hundreds of lines it gates and wrong for tens of millions. */
static void check_disjoint(gd_pool_t *p)
{
    long words = (p->nline + 63) / 64;
    uint64_t *seen = calloc((size_t)words, sizeof(*seen));
    if (!seen) { p->gates |= GD_G_DISJOINT; return; }   /* cannot prove it    */

    for (int k = 0; k < GD_BK_N; k++)
        for (long i = 0; i < p->b[k].n; i++) {
            long ix = line_idx(p, p->b[k].line[i]);
            if (ix < 0 || ix >= p->nline) { p->gates |= GD_G_DISJOINT; continue; }
            if (bm_get(seen, ix)) p->gates |= GD_G_DISJOINT;
            else                  bm_set(seen, ix);
        }
    free(seen);
}

/* lines_kept is attributed AFTER the lists are final, because the DS/DD
 * balance decides how many of a window's candidates survive and no counter
 * taken during the enumeration would know that yet. This is also why the CSV
 * rows are written at the end of the build rather than inside the window
 * loop. */
static void attribute_lines(gd_pool_t *p)
{
    for (int k = 0; k < GD_BK_N; k++)
        for (long i = 0; i < p->b[k].n; i++) {
            const char *va = (const char *)p->b[k].line[i];
            for (int w = 0; w < p->nwin_seen; w++) {
                if (!p->wp[w].keep) continue;
                const char *b0 = (const char *)p->wp[w].ck->virt;
                if (va >= b0 && va < b0 + p->wp[w].ck->bytes) {
                    p->win[w].lines_kept++;
                    break;
                }
            }
        }
}

static void write_window_csv(const gd_pool_t *p, FILE *f)
{
    if (!f) return;
    /* -1 is a non-seekable stream (a pipe); a fresh one still needs the
     * header, so treat "unknown" like "empty". */
    off_t at = ftello(f);
    if (at <= 0)
        fprintf(f, "window_id,page_kind,base_pa,base_cha,seed_pa,seed_box,"
                   "seed_purity,shadow_n,shadow_bad,shadow_purity_min,"
                   "cha_check_n,cha_check_bad,lines_kept,gate_flags\n");
    for (int i = 0; i < p->nwin_seen; i++) {
        const gd_window_t *w = &p->win[i];
        fprintf(f, "%d,%s,0x%" PRIx64 ",%d,0x%" PRIx64 ",%d,%.4f,%d,%d,%.4f,"
                   "%d,%d,%ld,0x%04x\n",
                w->window_id, plat_page_name(w->page_kind), w->base_pa,
                w->base_cha, w->seed_pa, w->seed_box, w->seed_purity,
                w->shadow_n, w->shadow_bad, w->shadow_purity_min,
                w->cha_check_n, w->cha_check_bad, w->lines_kept, w->gate_flags);
    }
    fflush(f);
}

/* ------------------------------------------------------------------ build -- */

gd_pool_t *gd_pool_build(const gd_pool_cfg_t *cfg, plat_cha_t *cha,
                         FILE *win_csv, char *why, size_t nwhy)
{
    if (why && nwhy) why[0] = '\0';
    if (!cfg || !cha || !cfg->map_ref) {
        say(why, nwhy, "gd_pool_build: null cfg, cha handle or map_ref");
        return NULL;
    }
    if (cfg->arena_bytes == 0 || cfg->class_ops == 0 ||
        cfg->class_cpu < 0 || cfg->hammer_k < 4 ||
        cfg->purity_min <= 0.0 || cfg->purity_min > 1.0 ||
        cfg->cha_x < 0 || cfg->cha_x >= PLAT_CHA_MAX ||
        cfg->box_m < 0 || cfg->box_d < 0 || cfg->box_m == cfg->box_d) {
        /* hammer_k < 4 is refused by plat_addr_cha_probe() itself; catching it
         * here keeps the diagnostic in the module the caller configured. */
        say(why, nwhy, "gd_pool_build: bad cfg (arena=%" PRIu64 " ops=%u cpu=%d "
                       "k=%d purity=%.3f X=%d M=%d D=%d)",
            cfg->arena_bytes, cfg->class_ops, cfg->class_cpu, cfg->hammer_k,
            cfg->purity_min, cfg->cha_x, cfg->box_m, cfg->box_d);
        return NULL;
    }
    if (cfg->class_ops > (1u << 28)) {
        say(why, nwhy, "gd_pool_build: class_ops %u would overflow the retry's "
                       "doubling", cfg->class_ops);
        return NULL;
    }

    gd_pool_t *p = calloc(1, sizeof(*p));
    if (!p) { say(why, nwhy, "out of memory"); return NULL; }
    p->cfg = *cfg;
    p->cfg.y = NULL;                 /* the borrowed set is copied below      */
    if (cfg->y) p->y = *cfg->y;
    for (int i = 0; i < PLAT_CHA_MAX; i++) p->yidx[i] = -1;
    /* A malformed Y is refused rather than trimmed. A member equal to X, or
     * one out of range, would silently contribute zero candidates, q would
     * come out 0, and DS and DD would both be empty -- which looks exactly
     * like "this topology cannot build the diff-CHA arms" (ds §10 item 9) when
     * it is in fact a caller bug. */
    if (p->y.n < 0 || p->y.n > PLAT_CHA_MAX) {
        say(why, nwhy, "gd_pool_build: companion set size %d out of range",
            p->y.n);
        goto fail;
    }
    for (int i = 0; i < p->y.n; i++) {
        int c = p->y.cha[i];
        if (c < 0 || c >= PLAT_CHA_MAX || c == cfg->cha_x) {
            say(why, nwhy, "gd_pool_build: companion CHA %d is out of range or "
                           "is the victim CHA X", c);
            goto fail;
        }
        p->yidx[c] = i;
    }

    hi_flush_init();

    /* (1) the arena. plat_buf_alloc's own diagnostic already names the sysfs
     * command that would reserve the missing hugepages, so this only has to
     * say which request failed. */
    if (plat_buf_alloc(&p->arena, (size_t)cfg->arena_bytes, cfg->home_node,
                       cfg->page) != 0) {
        say(why, nwhy, "plat_buf_alloc(%" PRIu64 " B, node %d, %s) failed",
            cfg->arena_bytes, cfg->home_node, plat_page_name(cfg->page));
        goto fail;
    }
    p->nline = (long)(p->arena.bytes / GD_LINE);
    p->excl  = calloc((size_t)((p->nline + 63) / 64), sizeof(uint64_t));
    size_t nwin_max = split_windows(&p->arena, NULL, 0);
    p->wchunk = calloc(nwin_max, sizeof(*p->wchunk));
    p->win    = calloc(nwin_max, sizeof(*p->win));
    p->wp     = calloc(nwin_max, sizeof(*p->wp));
    if (!p->excl || !p->wchunk || !p->win || !p->wp) {
        say(why, nwhy, "out of memory for the window records");
        goto fail;
    }
    split_windows(&p->arena, p->wchunk, nwin_max);

    /* (2) the classifier's counters. A partial open is not a measured zero:
     * a hole in the per-box vector is exactly how a wrong dominant box gets
     * published (plat_pmon_imc.h). */
    int nimc = 0, nm2m = 0;
    const plat_imc_evt_t *ie = ipm_imc_evt(&nimc);
    const plat_imc_evt_t *me = ipm_m2m_evt(&nm2m);
    p->imc = plat_imc_open(cfg->home_sock, ie, nimc);
    if (!p->imc) {
        say(why, nwhy, "no per-box uncore_imc counters on socket %d "
                       "(perf_event_paranoid? MSR 0x2ff0 left frozen?)",
            cfg->home_sock);
        goto fail;
    }
    if (plat_imc_unavailable(p->imc)) {
        say(why, nwhy, "%d uncore_imc (box,event) fds on socket %d would read "
                       "as unavailable", plat_imc_unavailable(p->imc),
            cfg->home_sock);
        goto fail;
    }
    p->m2m = plat_m2m_open(cfg->home_sock, me, nm2m);   /* may be NULL        */

    /* (3) the hammer and the classifier BOTH run here, and both need the core
     * ramped and its prefetchers off -- a prefetcher turns one line's loop
     * into its neighbourhood's and smears the argmax across the slices the
     * neighbours hash to (plat_addr_map.h). */
    if (plat_cpu_pin_and_ramp(cfg->class_cpu) == 0) {
        say(why, nwhy, "could not pin to class_cpu %d", cfg->class_cpu);
        goto fail;
    }
    if (plat_cpu_prefetch_off(cfg->class_cpu) < 0) {
        say(why, nwhy, "MSR 0x1a4 write failed on cpu %d (not root, or the msr "
                       "module is not loaded)", cfg->class_cpu);
        goto fail;
    }

    /* (4) TOR_INSERTS.IA is the event plat_addr_cha_probe() reads: a demand
     * read lights its home CHA's iA insert counter, and nothing else in the
     * box distinguishes one line's home from ambient as cleanly. */
    {
        const plat_cha_evt_t HAM[1] = {
            { "tor_ia", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
              (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
        };
        if (plat_cha_program(cha, HAM, 1) < 0) {
            say(why, nwhy, "plat_cha_program(TOR_INSERTS.IA) failed");
            goto fail;
        }
    }

    /* (5) one window per physically-contiguous chunk. A 1 GiB page is one
     * chunk, and a merged run is SPLIT at every 1 GiB boundary by
     * split_windows() so that each window stays inside the one window the
     * archived map can answer for. */
    for (size_t i = 0; i < nwin_max; i++) {
        int keep = verify_window(p, cha, (int)i, &p->wchunk[i],
                                 &p->win[i], &p->wp[i]);
        p->nwin_seen++;
        if (keep) p->nwin_keep++;
        else      p->gates |= p->win[i].gate_flags;
    }
    if (p->nwin_keep == 0) {
        say(why, nwhy, "no window survived verification (%d attempted; "
                       "gate_flags 0x%04x)", p->nwin_seen, p->gates);
        write_window_csv(p, win_csv);
        goto fail;
    }

    /* (6)-(8) enumerate, balance, shuffle, split. */
    if (enumerate(p, why, nwhy) != 0) goto fail;

    /* (9) and the books. */
    check_disjoint(p);
    attribute_lines(p);

    uint64_t h = FNV_BASIS;
    for (int i = 0; i < p->nwin_seen; i++) {
        if (!p->wp[i].keep) continue;
        h = fnv1a_u64(h, p->win[i].base_pa);
        h = fnv1a_u64(h, p->win[i].seed_pa);
        h = fnv1a_u64(h, (uint64_t)p->win[i].seed_box);
    }
    p->window_set_id = h;

    write_window_csv(p, win_csv);

    /* The verification counters are done; the run's own measurement handles
     * are gd_pmon's, opened separately. Leaving these open would hold four
     * extra perf fds per box for the whole campaign. */
    plat_imc_close(p->imc); p->imc = NULL;
    if (p->m2m) { plat_imc_close(p->m2m); p->m2m = NULL; }
    plat_cha_shutter(cha, 1);
    return p;

fail:
    gd_pool_free(p);
    return NULL;
}

void gd_pool_free(gd_pool_t *p)
{
    if (p) free(p->wchunk);
    if (!p) return;
    for (int k = 0; k < GD_BK_N; k++) free(p->b[k].line);
    free(p->excl);
    free(p->win);
    free(p->wp);
    if (p->imc) plat_imc_close(p->imc);
    if (p->m2m) plat_imc_close(p->m2m);
    plat_buf_free(&p->arena);
    free(p);
}

/* ------------------------------------------------------------------ takes -- */

long gd_pool_list_lines(const gd_pool_t *p, gd_loc_t which)
{
    if (!p || (int)which < 0 || (int)which > GD_BK_PROBE) return -1;
    return p->b[(int)which].n;
}

/*
 * The ring. A take that would run past the end RE-SHUFFLES with a new seed,
 * resets the cursor, bumps the generation and raises recycled -- it does not
 * hand out a slice that straddles the wrap, because such a slice would contain
 * the same line twice and every "at most once per line" claim downstream would
 * be false.
 *
 * A want larger than the WHOLE list is refused (-1). That is not the same
 * event: it means the rung being asked for cannot be run in one window at all,
 * and plan §3 says such a rung must be refused up front rather than allowed to
 * wrap quietly and report a rate it did not sustain over fresh lines.
 */
static int bucket_take(gd_pool_t *p, int bi, long want, gd_slice_t *out)
{
    if (!p || !out || bi < 0 || bi > GD_BK_PROBE || want <= 0) return -1;
    gd_bucket_t *b = &p->b[bi];
    if (want > b->n) return -1;

    if (b->cursor + want > b->n) {
        uint64_t ns = hi_mix64(&b->seed);
        shuffle_ptrs(b->line, b->n, ns);
        b->cursor = 0;
        p->generation++;
        b->generation = p->generation;
        p->recycled = 1;
    }
    out->lines      = b->line + b->cursor;
    out->n          = want;
    out->generation = b->generation;
    out->id         = slice_id(bi, b->cursor, want, b->generation);
    b->cursor      += want;
    return 0;
}

int gd_pool_take_probe(gd_pool_t *p, long want, gd_slice_t *out)
{
    return bucket_take(p, GD_BK_PROBE, want, out);
}

int gd_pool_take_press(gd_pool_t *p, gd_loc_t loc, long want, int nworker,
                       gd_slice_t *per_worker, gd_slice_t *whole)
{
    if (!p || !per_worker || nworker <= 0) return -1;
    if ((int)loc < 0 || (int)loc >= GD_LOC_N) return -1;
    /* A worker with an empty slice starves on its first token and looks like a
     * paced pool that simply issued nothing. Refuse instead. */
    if (want < nworker) return -1;

    gd_slice_t all;
    if (bucket_take(p, (int)loc, want, &all) != 0) return -1;

    long base_off = p->b[(int)loc].cursor - want;   /* cursor before the take */
    long at = 0;
    for (int i = 0; i < nworker; i++) {
        long n = want / nworker + (i < want % nworker ? 1 : 0);
        per_worker[i].lines      = all.lines + at;
        per_worker[i].n          = n;
        per_worker[i].generation = all.generation;
        per_worker[i].id         = slice_id((int)loc, base_off + at, n,
                                            all.generation);
        at += n;
    }
    if (whole) *whole = all;
    return 0;
}

/* ---------------------------------------------------------- cell mechanics -- */

void gd_pool_flush_slice(const gd_slice_t *s)
{
    if (!s || !s->lines) return;
    for (long i = 0; i < s->n; i++)
        hi_flush_line((volatile void *)s->lines[i]);
    /* CLFLUSHOPT is only ordered by a store fence; without this the first
     * timed load can race the flush of its own line and read a hit. */
    _mm_sfence();
}

void gd_pool_prewalk(gd_pool_t *p)
{
    if (!p) return;
    volatile uint64_t sink = 0;
    for (size_t c = 0; c < p->arena.nchunks; c++) {
        const plat_chunk_t *ck = &p->arena.chunks[c];
        for (size_t off = 0; off + 8 <= ck->bytes; off += 4096)
            sink += *(volatile uint64_t *)((char *)ck->virt + off);
    }
    (void)sink;
    _mm_mfence();
    /* ORDER: this leaves one line per 4 KiB in the cache, so the caller must
     * flush the slice AFTER calling this, never before -- otherwise the walk
     * un-colds part of the very window it was supposed to prepare. */
}

int gd_slice_disjoint(const gd_slice_t *a, const gd_slice_t *b)
{
    if (!a || !b || a->n <= 0 || b->n <= 0) return 1;
    /*
     * A POINTER-RANGE TEST, AND WHY IT IS EXACT HERE. Every entry of a bucket
     * array is a distinct line (the enumeration visits each line once), and
     * the five bucket arrays were verified pairwise line-disjoint at build
     * time (GD_G_DISJOINT). So two slices this pool handed out share a line if
     * and only if their entry ranges overlap inside one array. That is O(1);
     * comparing tens of millions of VAs pairwise is not.
     *
     * It is only valid for slices from THIS module. A caller that builds a
     * gd_slice_t by hand around memory of its own gets an answer about pointer
     * ranges, not about lines.
     */
    uintptr_t a0 = (uintptr_t)a->lines, a1 = a0 + (uintptr_t)a->n * sizeof(*a->lines);
    uintptr_t b0 = (uintptr_t)b->lines, b1 = b0 + (uintptr_t)b->n * sizeof(*b->lines);
    return !(a0 < b1 && b0 < a1);
}

/* ------------------------------------------------------------ accessors --- */

int      gd_pool_generation(const gd_pool_t *p)   { return p ? p->generation : 0; }
int      gd_pool_recycled(const gd_pool_t *p)     { return p ? p->recycled : 0; }
uint64_t gd_pool_window_set_id(const gd_pool_t *p){ return p ? p->window_set_id : 0; }
int      gd_pool_nwindows(const gd_pool_t *p)     { return p ? p->nwin_keep : 0; }
int      gd_pool_nwindows_seen(const gd_pool_t *p){ return p ? p->nwin_seen : 0; }
unsigned gd_pool_gate_flags(const gd_pool_t *p)   { return p ? p->gates : 0; }
long     gd_pool_skipped_cha(const gd_pool_t *p)  { return p ? p->skipped_cha : 0; }
long     gd_pool_skipped_imc(const gd_pool_t *p)  { return p ? p->skipped_imc : 0; }
uint64_t gd_pool_arena_bytes(const gd_pool_t *p)  { return p ? (uint64_t)p->arena.bytes : 0; }

const gd_window_t *gd_pool_window(const gd_pool_t *p, int i)
{
    if (!p || i < 0 || i >= p->nwin_seen) return NULL;
    return &p->win[i];
}
