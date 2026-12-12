/**
 * File: src/experiments/dram_bwlat/db_pool.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Implementation of db_pool.h. Design spec §3.3, §3.4; plan Task 2.
 *
 *   The window-verification half (sparse touch, base-CHA hammer, map
 *   cross-check, imc seed, shadow lines, permanent exclusion of every
 *   classified line) follows gd_pool.c step for step, because those two
 *   predicates are rig facts and not this experiment's opinion. The
 *   ENUMERATION half is different and is what this file exists for: three
 *   buckets over a common CHA set, one quota per CHA, and a round-robin
 *   interleave that makes every contiguous slice exactly uniform.
 */


#include "db_pool.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <immintrin.h>

#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_imc.h"

#include "../home_interference/hi_chain.h"   /* hi_flush_init, hi_mix64      */
#include "../home_interference/hi_flush.h"   /* hi_flush_line                */
#include "../imc_pa_mapping/ipm_class.h"     /* the HOST classifier          */
#include "../imc_pa_mapping/ipm_vector.h"    /* dominant / purity            */

#define DB_LINE            64ull

/* A hammer that runs inside a fresh window's writeback storm reads noise
 * instead of a slice: one store per 2 MiB plus a 5 ms drain gives the storm
 * something to finish. Same constants as the mapping probe and gd_pool. */
#define DB_TOUCH_STRIDE    (2ull << 20)
#define DB_DRAIN_NS        5000000ull

#define DB_HAMMER_TRIES    3
#define DB_SHADOW_FLOOR    16      /* shadows ATTEMPTED, ds §3.3            */
#define DB_AGREE_FLOOR     16      /* shadows that must AGREE with the model */

/* How many times a window may be re-verified when the imc CLASSIFIER lost its
 * signal (DB_W_SEED / DB_W_SHADOW).
 *
 * The classifier is a WORK-minus-matched-IDLE measurement of four per-box CAS
 * counters, and ambient memory traffic from anything else on the machine lands
 * in both halves. It is BURSTY: on 2026-08-28 the same 1 GiB window classified
 * with shadow_purity_min 0.9837 at one attempt and 0.3787 twenty minutes
 * later, on the same boot and the same PA. A retry is the honest response --
 * the window either verifies or it does not, and lowering --purity-min instead
 * would weaken the very predicate that makes every other line's label
 * evidence. A HAMMER or MAP failure is NOT retried: those say the address map
 * does not describe this window, which no amount of waiting changes. */
#define DB_WINDOW_TRIES    3
#define DB_RETRY_DRAIN_NS  200000000ull
#define DB_CLASS_SETTLE_US 200

/* The archived PA->CHA map carries the low delta table for PA[29:6] and no
 * high table, so plat_addr_cha_of() refuses any PA outside the 1 GiB window
 * its base_pa names -- and plat_buf_alloc MERGES physically adjacent hugepages
 * into one chunk. Splitting at every 1 GiB boundary is not a workaround: one
 * hammered base and one classified imc seed PER GIGABYTE is what ds §3.3
 * asks for. */
#define DB_MAP_WIN_BYTES   (1ull << 30)

/* ------------------------------------------------------------------ types -- */

typedef struct {
    volatile uint64_t **line;
    uint8_t            *ci;       /* member index in C, parallel to @line    */
    long                n;
    long                cursor;
    long                per_cha;  /* n / |C|                                 */
    int                 stride;   /* |C|                                     */
    int                 generation;
    uint64_t            seed;
} db_bk_t;

typedef struct {
    const plat_chunk_t *ck;
    plat_addr_map_t     map;      /* archived low table + hammered base_cha  */
    gd_map_t            imc;      /* term set + this window's measured seed  */
    int                 keep;
} db_wpriv_t;

struct db_pool {
    plat_buf_t     arena;
    db_pool_cfg_t  cfg;           /* copy; .c is replaced by the owned set   */
    db_cha_set_t   cset;
    int            cidx[PLAT_CHA_MAX];   /* cha -> index in C, else -1       */

    plat_chunk_t  *wchunk;
    db_window_t   *win;
    db_wpriv_t    *wp;
    int            nwin_seen, nwin_keep;

    db_bk_t        b[DB_BK_N];

    uint64_t      *excl;          /* one bit per arena line: never enumerate */
    long           nline;

    long           skipped_cha, skipped_imc;
    unsigned       gates;         /* DB_G_DISJOINT only                      */
    unsigned       wdrop;         /* OR of every dropped window's DB_W_*     */
    int            generation, recycled;
    uint64_t       window_set_id;

    /* live only for the duration of db_pool_build() */
    plat_imc_t    *imc;
    plat_imc_t    *m2m;
};

const char *db_bucket_name(db_bucket_t b)
{
    switch (b) {
    case DB_BK_PROBE:      return "probe";
    case DB_BK_PRESS_SAME: return "press_same";
    case DB_BK_PRESS_DIFF: return "press_diff";
    default:               return "?";
    }
}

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

/* FNV-1a 64, fed one byte at a time in explicit little-endian order, so a
 * slice id is reproducible from the manifest on any machine. */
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

static void bm_set(uint64_t *bm, long bit)   { bm[bit >> 6] |= 1ull << (bit & 63); }
static int  bm_get(const uint64_t *bm, long bit)
{
    return (bm[bit >> 6] >> (bit & 63)) & 1ull;
}

static long line_idx(const db_pool_t *p, const volatile uint64_t *va)
{
    return (long)(((const char *)va - (const char *)p->arena.base) / (long)DB_LINE);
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

/* Classify ONE line with the host actor; return its uncore_imc_N box id or -1.
 * PRECONDITION: the PMON shutter is OPEN and the caller is pinned to
 * cfg->class_cpu with its prefetchers off. */
static int classify_pa(db_pool_t *p, const plat_chunk_t *ck, uint64_t pa,
                       double *purity_out)
{
    ipm_class_t c = {
        .actor     = IPM_ACT_HOST,
        .tg        = NULL,
        .dev_hint  = 0,
        .ops       = p->cfg.class_ops,
        .host_cpu  = p->cfg.class_cpu,
        .imc       = p->imc,
        .m2m       = p->m2m,
        .settle_us = DB_CLASS_SETTLE_US,
    };
    volatile uint64_t *va =
        (volatile uint64_t *)((char *)ck->virt + (size_t)(pa - ck->phys));

    double purity = 0.0;
    int    box    = -1;

    /* Three attempts at 1x, 2x and 4x the ops. The retry is for G_SIGNAL --
     * the WORK window not standing clear of its matched IDLE window -- which
     * on a shared machine is a transient, and more ops is the only lever that
     * moves it. A line that still earns no label is recorded UNLABELLED, never
     * guessed. */
    for (int attempt = 0; attempt < 3; attempt++) {
        ipm_cell_t cell;
        if (attempt > 0) c.ops = p->cfg.class_ops << attempt;
        if (ipm_class_run(&c, va, pa, &cell) != 0) { purity = 0.0; break; }
        purity = ipm_vec_purity(&cell.vec);
        unsigned g = ipm_vec_gates(&cell.vec, cell.completed_ops,
                                   p->cfg.purity_min);
        if (g & (IPM_G_SIGNAL | IPM_G_PURITY)) continue;
        int slot = ipm_vec_dominant(&cell.vec, NULL, NULL);
        if (slot < 0) continue;
        /* A handle SLOT is not a box id: plat_imc_box_id() is the only mapping
         * to uncore_imc_N, and every placement decision downstream is written
         * in box labels. */
        box = plat_imc_box_id(p->imc, slot);
        break;
    }
    if (purity_out) *purity_out = purity;
    return box;
}

/* ---------------------------------------------------------------- windows -- */

static size_t split_windows(const plat_buf_t *a, plat_chunk_t *out, size_t max)
{
    size_t n = 0;
    for (size_t i = 0; i < a->nchunks; i++) {
        const plat_chunk_t *ck = &a->chunks[i];
        size_t off = 0;
        while (off < ck->bytes) {
            uint64_t pa   = ck->phys + (uint64_t)off;
            uint64_t next = (pa + DB_MAP_WIN_BYTES) & ~(DB_MAP_WIN_BYTES - 1);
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

/* Verify ONE window. Returns 1 to keep it, 0 to drop it; @w is filled either
 * way, because a dropped window still owes raw/pool_windows.csv a row.
 * @w->gate_flags carries DB_W_* -- window drop REASONS, not cell gates. */
/* One row per classified line, kept whether the window survives or not. */
static void line_row(FILE *f, int sock, int wid, int attempt, const char *kind,
                     long idx, uint64_t pa, int obs, int pred, double purity)
{
    if (!f) return;
    if (ftello(f) <= 0)
        fprintf(f, "home_sock,window_id,attempt,kind,line_idx,pa,obs_box,"
                   "pred_box,purity\n");
    fprintf(f, "%d,%d,%d,%s,%ld,0x%" PRIx64 ",%d,%d,%.4f\n",
            sock, wid, attempt, kind, idx, pa, obs, pred, purity);
}

static int verify_window(db_pool_t *p, plat_cha_t *cha, int wid, int attempt,
                         const plat_chunk_t *ck, db_window_t *w, db_wpriv_t *wp,
                         FILE *line_csv)
{
    const db_pool_cfg_t *cfg = &p->cfg;

    memset(w, 0, sizeof(*w));
    w->window_id = wid;
    w->attempt   = attempt;
    w->page_kind = p->arena.page;
    w->base_pa   = ck->phys;
    w->base_cha  = -1;
    w->seed_box  = -1;
    /* -1 is the "no shadow was ever classified" marker: a window dropped at
     * the hammer never reaches the shadow loop, and 1.0000 there would read as
     * a perfect verification. */
    w->shadow_purity_min = -1.0;
    wp->ck   = ck;
    wp->keep = 0;

    /* (a) sparse touch + drain. */
    for (size_t off = 0; off < ck->bytes; off += (size_t)DB_TOUCH_STRIDE)
        *(volatile uint64_t *)((char *)ck->virt + off) = (uint64_t)off;
    _mm_mfence();
    spin_ns(DB_DRAIN_NS);

    /* (b) the base_cha hammer. */
    int64_t hit = 0, runner = 0;
    for (int a = 0; a < DB_HAMMER_TRIES && w->base_cha < 0; a++)
        w->base_cha = plat_addr_cha_probe(cha, cfg->home_sock, 0,
                                          (volatile uint64_t *)ck->virt,
                                          cfg->hammer_k, &hit, &runner);
    if (w->base_cha < 0) {
        w->drop_reasons |= DB_W_HAMMER;
        return 0;
    }

    /* (c) the window map: archived low table, measured base. */
    wp->map          = *cfg->map_ref;
    wp->map.base_pa  = ck->phys;
    wp->map.base_cha = w->base_cha;

    /* (d) cross-check predicted vs hammered on fresh lines. A hammer that
     * returns -1 did not localize; that is noise, not a mismatch, so it is
     * skipped rather than counted bad. */
    uint64_t rng   = cfg->seed ^ ((uint64_t)wid << 32) ^ 0x9e3779b97f4a7c15ull;
    uint64_t lines = (uint64_t)(ck->bytes / DB_LINE);
    for (int k = 0; k < cfg->cha_check; k++) {
        uint64_t off = (hi_mix64(&rng) % lines) * DB_LINE;
        uint64_t pa  = ck->phys + off;
        int pred = plat_addr_cha_of(&wp->map, pa);
        if (pred < 0) continue;
        int meas = plat_addr_cha_probe(cha, cfg->home_sock, 0,
                                       (volatile uint64_t *)((char *)ck->virt + off),
                                       cfg->hammer_k, NULL, NULL);
        if (meas < 0) continue;
        w->cha_check_n++;
        if (meas != pred) w->cha_check_bad++;
    }
    if (w->cha_check_bad > 0) {
        w->drop_reasons |= DB_W_CHACHECK;
        return 0;
    }

    /* The classifier reads perf uncore boxes, which the CHA shutter gates. */
    plat_cha_shutter(cha, 0);

    /* (e) the imc seed, taken from the middle of the window rather than the
     * base line the hammer just pounded. */
    uint64_t seed_pa = ck->phys + ((ck->bytes / 2) & ~(DB_LINE - 1));
    w->seed_pa  = seed_pa;
    w->seed_box = classify_pa(p, ck, seed_pa, &w->seed_purity);
    line_row(line_csv, cfg->home_sock, wid, attempt, "seed", -1, seed_pa,
             w->seed_box, -1, w->seed_purity);

    int ok = (w->seed_box >= 0 && w->seed_purity >= cfg->purity_min);
    wp->imc = cfg->imc;
    if (ok && gd_map_set_seed(&wp->imc, seed_pa, w->seed_box) != 0)
        ok = 0;              /* an odd box: this rig's model cannot make one  */
    if (!ok) w->drop_reasons |= DB_W_SEED;

    /* (f) shadow verification. Every shadow is classified even after the first
     * failure: shadow_bad is what says whether the model missed one line or
     * the whole window. */
    long want = cfg->shadow_min > DB_SHADOW_FLOOR ? cfg->shadow_min
                                                  : DB_SHADOW_FLOOR;
    const long agree_min = cfg->shadow_agree_min > DB_AGREE_FLOOR
                         ? cfg->shadow_agree_min : DB_AGREE_FLOOR;
    uint64_t *pas = calloc((size_t)want, sizeof(*pas));
    long got = 0;
    if (ok && !pas) { ok = 0; w->drop_reasons |= DB_W_SIGNAL; }
    if (ok) {
        got = gd_map_shadow_pick(ck->phys, (uint64_t)ck->bytes, seed_pa,
                                 want, cfg->seed ^ (uint64_t)wid, pas);
        if (got < DB_SHADOW_FLOOR) {
            /* Too small a window to exercise the model at both parities of
             * every flippable term. ds §3.3 has no weaker form of this. */
            ok = 0;
            w->drop_reasons |= DB_W_SIGNAL;
        } else {
            /* Every shadow is classified even after the first disagreement:
             * the window may already be lost, but shadow_bad is the number
             * that says whether the model missed ONE line or the whole
             * window, and that is what a later mapping epoch is re-fitted
             * from. */
            for (long i = 0; i < got; i++) {
                double pur = 0.0;
                int obs  = classify_pa(p, ck, pas[i], &pur);
                int pred = gd_map_box_of(&wp->imc, pas[i]);
                line_row(line_csv, cfg->home_sock, wid, attempt, "shadow", i,
                         pas[i], obs, pred, pur);
                w->shadow_n++;
                /* A line that earned no label, or that classified below the
                 * purity bar, is NOT evidence in either direction -- see the
                 * header's note. It is recorded and skipped, never counted as
                 * a model failure. */
                if (obs < 0 || pur < cfg->purity_min) continue;
                w->shadow_labelled++;
                if (w->shadow_purity_min < 0.0 || pur < w->shadow_purity_min)
                    w->shadow_purity_min = pur;
                if (pred < 0 || obs != pred) w->shadow_bad++;
                else                         w->shadow_agree++;
            }
            if (w->shadow_bad > 0) { ok = 0; w->drop_reasons |= DB_W_SHADOW; }
            else if (w->shadow_agree < agree_min) {
                ok = 0;
                w->drop_reasons |= DB_W_SIGNAL;
            }
        }
    }

    plat_cha_shutter(cha, 1);

    /* (g) the classifier read the seed and every shadow thousands of times.
     * They are warm, so they are excluded from every list PERMANENTLY -- and
     * from the SAME array the verification used, so the exclusion does not
     * depend on gd_map_shadow_pick() staying deterministic. */
    if (ok) {
        bm_set(p->excl, line_idx(p, (const volatile uint64_t *)
                                 ((const char *)ck->virt + (seed_pa - ck->phys))));
        for (long i = 0; i < got; i++)
            bm_set(p->excl, line_idx(p, (const volatile uint64_t *)
                   ((const char *)ck->virt + (pas[i] - ck->phys))));
    }
    free(pas);

    if (!ok) return 0;
    wp->keep = 1;
    return 1;
}

/* -------------------------------------------------------------- enumerate -- */

/* Reservoir sampling (algorithm R). Taking "the first q" in address order
 * would make every list the LOW end of each CHA's candidate range -- a
 * systematic bias in exactly the PA bits the imc model is built from. */
static void reservoir_put(volatile uint64_t **slot, long q, long *seen,
                          volatile uint64_t *va, uint64_t *rng)
{
    long k = (*seen)++;
    if (k < q) { slot[k] = va; return; }
    uint64_t j = hi_mix64(rng) % (uint64_t)(k + 1);
    if ((long)j < q) slot[(long)j] = va;
}

typedef struct {
    int      pass;
    long    *cnt_m, *cnt_d;        /* per-C-member counts, then reservoir seen */
    volatile uint64_t **m, **d;    /* CHA-major, stride q                     */
    long     q;
    uint64_t rng;
} db_scan_t;

/* One pass over every line of every kept window. Pass 0 counts, pass 1 fills.
 * Two passes rather than a cached label: a 1 GiB arena would need 16 MB of
 * side table for the same answer, and the labelling rule stays in one place. */
static void scan_pass(db_pool_t *p, db_scan_t *s)
{
    const db_pool_cfg_t *cfg = &p->cfg;

    for (int i = 0; i < p->nwin_seen; i++) {
        if (!p->wp[i].keep) continue;
        const plat_chunk_t    *ck  = p->wp[i].ck;
        const plat_addr_map_t *map = &p->wp[i].map;
        const gd_map_t        *imc = &p->wp[i].imc;

        for (size_t off = 0; off + DB_LINE <= ck->bytes; off += (size_t)DB_LINE) {
            volatile uint64_t *va = (volatile uint64_t *)((char *)ck->virt + off);
            uint64_t pa = ck->phys + off;

            if (bm_get(p->excl, line_idx(p, va))) continue;

            int cha = plat_addr_cha_of(map, pa);
            if (cha < 0) { if (!s->pass) p->skipped_cha++; continue; }
            int box = gd_map_box_of(imc, pa);
            if (box < 0) { if (!s->pass) p->skipped_imc++; continue; }

            int ci = (cha < PLAT_CHA_MAX) ? p->cidx[cha] : -1;
            if (ci < 0) continue;          /* not a member of C: not ours     */
            if (s->pass && s->q == 0) continue;

            if (box == cfg->box_m) {
                if (!s->pass) s->cnt_m[ci]++;
                else reservoir_put(s->m + (long)ci * s->q, s->q,
                                   &s->cnt_m[ci], va, &s->rng);
            } else if (box == cfg->box_d) {
                if (!s->pass) s->cnt_d[ci]++;
                else reservoir_put(s->d + (long)ci * s->q, s->q,
                                   &s->cnt_d[ci], va, &s->rng);
            }
        }
    }
}

/* Seeded Fisher-Yates over a pointer run. */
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

/**
 * interleave - write a CHA-major array out in ROUND-ROBIN order.
 *
 * src is @nc blocks of @per entries (block i belongs to C[i]); the bucket
 * becomes entry j*@nc + i = src[i*@per + j], and @ci records each entry's
 * member index. That layout is what makes ANY contiguous run of k*@nc entries
 * hold exactly k lines from every member of C -- the property the ds asks for
 * and that a global shuffle only gives in expectation.
 */
static void interleave(volatile uint64_t **dst, uint8_t *ci,
                       volatile uint64_t *const *src, int nc, long per)
{
    for (long j = 0; j < per; j++)
        for (int i = 0; i < nc; i++) {
            dst[j * (long)nc + i] = src[(long)i * per + j];
            ci [j * (long)nc + i] = (uint8_t)i;
        }
}

/**
 * repermute - the freshness shuffle for a ring wrap.
 *
 * Permutes the GROUPS of |C| entries, and the entries inside each group.
 * Neither can change a group's CHA census, so uniformity survives every wrap;
 * a global Fisher-Yates would destroy it, which is why db_pool cannot reuse
 * gd_pool's wrap.
 */
static void repermute(db_bk_t *b, uint64_t seed)
{
    const int  nc  = b->stride;
    const long grp = b->per_cha;
    if (nc <= 0 || grp <= 1) return;

    uint64_t s = seed;
    /* group order */
    for (long i = grp - 1; i > 0; i--) {
        long j = (long)(hi_mix64(&s) % (uint64_t)(i + 1));
        for (int k = 0; k < nc; k++) {
            volatile uint64_t *t = b->line[i * nc + k];
            uint8_t            c = b->ci[i * nc + k];
            b->line[i * nc + k] = b->line[j * nc + k];
            b->ci  [i * nc + k] = b->ci  [j * nc + k];
            b->line[j * nc + k] = t;
            b->ci  [j * nc + k] = c;
        }
    }
    /* within-group order */
    for (long g = 0; g < grp; g++)
        for (int i = nc - 1; i > 0; i--) {
            int j = (int)(hi_mix64(&s) % (uint64_t)(i + 1));
            volatile uint64_t *t = b->line[g * nc + i];
            uint8_t            c = b->ci[g * nc + i];
            b->line[g * nc + i] = b->line[g * nc + j];
            b->ci  [g * nc + i] = b->ci  [g * nc + j];
            b->line[g * nc + j] = t;
            b->ci  [g * nc + j] = c;
        }
}

static int bk_alloc(db_bk_t *b, long per, int nc)
{
    b->n       = per * (long)nc;
    b->per_cha = per;
    b->stride  = nc;
    b->cursor  = 0;
    if (b->n <= 0) return 0;
    b->line = calloc((size_t)b->n, sizeof(*b->line));
    b->ci   = calloc((size_t)b->n, sizeof(*b->ci));
    return (b->line && b->ci) ? 0 : -1;
}

static int enumerate(db_pool_t *p, char *why, size_t nwhy)
{
    db_scan_t s;
    memset(&s, 0, sizeof(s));
    const int nc = p->cset.n;

    s.cnt_m = calloc((size_t)nc, sizeof(long));
    s.cnt_d = calloc((size_t)nc, sizeof(long));
    if (!s.cnt_m || !s.cnt_d) {
        say(why, nwhy, "out of memory sizing the per-CHA candidate counts");
        free(s.cnt_m); free(s.cnt_d);
        return -1;
    }

    s.pass = 0;
    scan_pass(p, &s);

    /* THE BALANCE. One quota for every member of C on BOTH boxes: the binding
     * minimum over all 2*|C| candidate counts. plan Task 2's acceptance is
     * exactly this -- when one CHA is short, EVERY CHA shrinks to the common
     * minimum, and no member is ever dropped. That is what makes the two
     * arms' weight templates identical by construction rather than by a
     * later correction. */
    long q = s.cnt_m[0];
    int  binding = 0;
    for (int i = 0; i < nc; i++) {
        if (s.cnt_m[i] < q) { q = s.cnt_m[i]; binding = i; }
        if (s.cnt_d[i] < q) { q = s.cnt_d[i]; binding = i; }
    }
    (void)binding;
    s.q = q;
    if (q <= 0) {
        say(why, nwhy, "a member of C has no candidate line on box %d or %d "
                       "(quota 0 over %d CHAs); enlarge --arena-mib",
            p->cfg.box_m, p->cfg.box_d, nc);
        free(s.cnt_m); free(s.cnt_d);
        return -1;
    }

    s.m = calloc((size_t)(q * nc), sizeof(*s.m));
    s.d = calloc((size_t)(q * nc), sizeof(*s.d));
    if (!s.m || !s.d) {
        say(why, nwhy, "out of memory for 2 x %ld line pointers", q * nc);
        free(s.m); free(s.d); free(s.cnt_m); free(s.cnt_d);
        return -1;
    }

    s.pass = 1;
    s.rng  = p->cfg.seed ^ 0x5851f42d4c957f2dull;
    memset(s.cnt_m, 0, (size_t)nc * sizeof(long));
    memset(s.cnt_d, 0, (size_t)nc * sizeof(long));
    scan_pass(p, &s);
    free(s.cnt_m);
    free(s.cnt_d);

    /* Shuffle WITHIN each CHA block, before the interleave. The two pressure
     * buckets get two different streams -- they are different address sets, so
     * there is no pairing to preserve (unlike gd_pool's DS/DD, which share
     * one). */
    for (int i = 0; i < nc; i++) {
        shuffle_ptrs(s.m + (long)i * q, q, fnv1a_u64(p->cfg.seed, (uint64_t)(1 + i)));
        shuffle_ptrs(s.d + (long)i * q, q, fnv1a_u64(p->cfg.seed, (uint64_t)(1001 + i)));
    }

    /* THE SPLIT IS PER CHA BLOCK, not a global prefix: the probe takes the
     * first `reserve` entries of every CHA's block and press_same takes the
     * rest, so both stay exactly uniform over C and stay disjoint by
     * construction. */
    long reserve = p->cfg.probe_per_cha > 0 ? p->cfg.probe_per_cha : q / 8;
    if (reserve < 1)     reserve = 1;
    if (reserve > q - 1) reserve = q - 1;   /* press_same must not be empty   */
    const long press_per = q - reserve;

    if (bk_alloc(&p->b[DB_BK_PROBE], reserve, nc) != 0 ||
        bk_alloc(&p->b[DB_BK_PRESS_SAME], press_per, nc) != 0 ||
        bk_alloc(&p->b[DB_BK_PRESS_DIFF], q, nc) != 0) {
        say(why, nwhy, "out of memory for the three buckets");
        free(s.m); free(s.d);
        return -1;
    }

    /* Interleave. The probe and press_same halves are two disjoint sub-blocks
     * of the same per-CHA block, so they are interleaved from two offsets of
     * the same array. */
    {
        volatile uint64_t **tmp = calloc((size_t)(q * nc), sizeof(*tmp));
        if (!tmp) {
            say(why, nwhy, "out of memory for the interleave scratch");
            free(s.m); free(s.d);
            return -1;
        }
        for (int i = 0; i < nc; i++)
            memcpy(tmp + (long)i * reserve, s.m + (long)i * q,
                   (size_t)reserve * sizeof(*tmp));
        interleave(p->b[DB_BK_PROBE].line, p->b[DB_BK_PROBE].ci,
                   tmp, nc, reserve);

        for (int i = 0; i < nc; i++)
            memcpy(tmp + (long)i * press_per, s.m + (long)i * q + reserve,
                   (size_t)press_per * sizeof(*tmp));
        interleave(p->b[DB_BK_PRESS_SAME].line, p->b[DB_BK_PRESS_SAME].ci,
                   tmp, nc, press_per);

        interleave(p->b[DB_BK_PRESS_DIFF].line, p->b[DB_BK_PRESS_DIFF].ci,
                   s.d, nc, q);
        free(tmp);
    }
    free(s.m);
    free(s.d);

    p->b[DB_BK_PROBE].seed      = fnv1a_u64(p->cfg.seed, 7);
    p->b[DB_BK_PRESS_SAME].seed = fnv1a_u64(p->cfg.seed, 8);
    p->b[DB_BK_PRESS_DIFF].seed = fnv1a_u64(p->cfg.seed, 9);
    return 0;
}

/* ---------------------------------------------------- disjointness + books -- */

static void check_disjoint(db_pool_t *p)
{
    long words = (p->nline + 63) / 64;
    uint64_t *seen = calloc((size_t)words, sizeof(*seen));
    if (!seen) { p->gates |= DB_G_DISJOINT; return; }   /* cannot prove it    */

    for (int k = 0; k < DB_BK_N; k++)
        for (long i = 0; i < p->b[k].n; i++) {
            long ix = line_idx(p, p->b[k].line[i]);
            if (ix < 0 || ix >= p->nline) { p->gates |= DB_G_DISJOINT; continue; }
            if (bm_get(seen, ix)) p->gates |= DB_G_DISJOINT;
            else                  bm_set(seen, ix);
        }
    free(seen);
}

static void attribute_lines(db_pool_t *p)
{
    for (int k = 0; k < DB_BK_N; k++)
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

/* One row per window ATTEMPT. Written as the attempt finishes, so a retried
 * window leaves every attempt's evidence behind instead of only its last. */
static void write_window_row(const db_pool_t *p, FILE *f, const db_window_t *w,
                             int attempt)
{
    if (!f) return;
    off_t at = ftello(f);
    if (at <= 0)
        fprintf(f, "home_sock,window_id,attempt,page_kind,base_pa,base_cha,"
                   "seed_pa,seed_box,seed_purity,shadow_n,shadow_labelled,"
                   "shadow_agree,shadow_bad,shadow_purity_min,cha_check_n,"
                   "cha_check_bad,lines_kept,drop_reasons\n");
    fprintf(f, "%d,%d,%d,%s,0x%" PRIx64 ",%d,0x%" PRIx64 ",%d,%.4f,%d,%d,%d,%d,"
               "%.4f,%d,%d,%ld,0x%02x\n",
            p->cfg.home_sock, w->window_id, attempt, plat_page_name(w->page_kind),
            w->base_pa, w->base_cha, w->seed_pa, w->seed_box, w->seed_purity,
            w->shadow_n, w->shadow_labelled, w->shadow_agree, w->shadow_bad,
            w->shadow_purity_min, w->cha_check_n, w->cha_check_bad,
            w->lines_kept, w->drop_reasons);
    fflush(f);
}

/* ------------------------------------------------------------------ build -- */

db_pool_t *db_pool_build(const db_pool_cfg_t *cfg, plat_cha_t *cha,
                         FILE *win_csv, FILE *line_csv, char *why, size_t nwhy)
{
    if (why && nwhy) why[0] = '\0';
    if (!cfg || !cha || !cfg->map_ref || !cfg->c) {
        say(why, nwhy, "db_pool_build: null cfg, cha handle, map_ref or C");
        return NULL;
    }
    if (cfg->arena_bytes == 0 || cfg->class_ops == 0 || cfg->class_cpu < 0 ||
        cfg->hammer_k < 4 || cfg->purity_min <= 0.0 || cfg->purity_min > 1.0 ||
        cfg->box_m < 0 || cfg->box_d < 0 || cfg->box_m == cfg->box_d) {
        say(why, nwhy, "db_pool_build: bad cfg (arena=%" PRIu64 " ops=%u cpu=%d "
                       "k=%d purity=%.3f M=%d D=%d)",
            cfg->arena_bytes, cfg->class_ops, cfg->class_cpu, cfg->hammer_k,
            cfg->purity_min, cfg->box_m, cfg->box_d);
        return NULL;
    }
    if (cfg->class_ops > (1u << 28)) {
        say(why, nwhy, "db_pool_build: class_ops %u would overflow the retry's "
                       "doubling", cfg->class_ops);
        return NULL;
    }
    if (cfg->c->n <= 1 || cfg->c->n > PLAT_CHA_MAX) {
        /* |C| == 1 is the single-CHA construction this experiment exists to
         * forbid (ds §0). It is refused here rather than run and labelled. */
        say(why, nwhy, "db_pool_build: |C| = %d; this experiment refuses a "
                       "common set smaller than 2 (single-CHA concentration "
                       "belongs to cha_imc_bottleneck)", cfg->c->n);
        return NULL;
    }

    db_pool_t *p = calloc(1, sizeof(*p));
    if (!p) { say(why, nwhy, "out of memory"); return NULL; }
    p->cfg   = *cfg;
    p->cfg.c = NULL;                    /* the borrowed set is copied below   */
    p->cset  = *cfg->c;
    for (int i = 0; i < PLAT_CHA_MAX; i++) p->cidx[i] = -1;
    for (int i = 0; i < p->cset.n; i++) {
        int c = p->cset.cha[i];
        if (c < 0 || c >= PLAT_CHA_MAX || p->cidx[c] >= 0) {
            say(why, nwhy, "db_pool_build: CHA %d in C is out of range or a "
                           "duplicate", c);
            goto fail;
        }
        p->cidx[c] = i;
    }

    hi_flush_init();

    /* (1) the arena. */
    if (plat_buf_alloc(&p->arena, (size_t)cfg->arena_bytes, cfg->home_node,
                       cfg->page) != 0) {
        say(why, nwhy, "plat_buf_alloc(%" PRIu64 " B, node %d, %s) failed",
            cfg->arena_bytes, cfg->home_node, plat_page_name(cfg->page));
        goto fail;
    }
    p->nline = (long)(p->arena.bytes / DB_LINE);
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

    /* (2) the classifier's counters. A PARTIAL open is not a measured zero: a
     * hole in the per-box vector is exactly how a wrong dominant box gets
     * published. */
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

    /* (3) the hammer and the classifier both need this core ramped with its
     * prefetchers off -- a prefetcher smears one line's argmax across its
     * neighbours' slices. */
    if (plat_cpu_pin_and_ramp(cfg->class_cpu) == 0) {
        say(why, nwhy, "could not pin to class_cpu %d", cfg->class_cpu);
        goto fail;
    }
    if (plat_cpu_prefetch_off(cfg->class_cpu) < 0) {
        say(why, nwhy, "MSR 0x1a4 write failed on cpu %d (not root, or the msr "
                       "module is not loaded)", cfg->class_cpu);
        goto fail;
    }

    /* (4) TOR_INSERTS.IA is the event plat_addr_cha_probe() reads. */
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

    /* (5) verify every window, retrying only a CLASSIFIER loss. */
    for (size_t i = 0; i < nwin_max; i++) {
        int keep = 0;
        for (int a = 0; a < DB_WINDOW_TRIES; a++) {
            keep = verify_window(p, cha, (int)i, a, &p->wchunk[i],
                                 &p->win[i], &p->wp[i], line_csv);
            write_window_row(p, win_csv, &p->win[i], a);
            if (keep) break;
            /* Only a CLASSIFIER loss is worth waiting out. A hammer or map
             * failure says the address map does not describe this window,
             * which no amount of waiting changes. A model DISAGREEMENT is not
             * retried either: repeating a measurement until it agrees is how
             * a wrong model survives. */
            if (!(p->win[i].drop_reasons & (DB_W_SEED | DB_W_SIGNAL))) break;
            if (a + 1 < DB_WINDOW_TRIES) spin_ns(DB_RETRY_DRAIN_NS);
        }
        p->nwin_seen++;
        if (keep) p->nwin_keep++;
        else      p->wdrop |= p->win[i].drop_reasons;
    }
    if (p->nwin_keep == 0) {
        say(why, nwhy, "no window survived verification on socket %d "
                       "(%d window(s); drop reasons 0x%02x%s)",
            cfg->home_sock, p->nwin_seen, p->wdrop,
            (p->wdrop & (DB_W_SEED | DB_W_SIGNAL))
                ? " -- the imc classifier lost its signal to ambient traffic; "
                  "see raw/pool_lines.csv, raise --class-ops, or wait for the "
                  "machine to go quiet"
                : "");
        goto fail;
    }

    /* (6) enumerate, balance, split, interleave. */
    if (enumerate(p, why, nwhy) != 0) goto fail;

    /* (7) the books. */
    check_disjoint(p);
    attribute_lines(p);
    /* lines_kept is only knowable AFTER the balance decides how many of each
     * window's candidates survive, so the per-attempt rows above carry 0 and
     * the kept windows get one final row (attempt = -1) that carries it. */
    for (int i = 0; i < p->nwin_seen; i++)
        if (p->wp[i].keep) write_window_row(p, win_csv, &p->win[i], -1);

    uint64_t h = FNV_BASIS;
    for (int i = 0; i < p->nwin_seen; i++) {
        if (!p->wp[i].keep) continue;
        h = fnv1a_u64(h, p->win[i].base_pa);
        h = fnv1a_u64(h, p->win[i].seed_pa);
        h = fnv1a_u64(h, (uint64_t)p->win[i].seed_box);
    }
    p->window_set_id = h;

    /* The verification handles are done; the run's measurement handles belong
     * to gd_pmon. Leaving these open would hold four extra perf fds per box
     * for the whole campaign. */
    plat_imc_close(p->imc); p->imc = NULL;
    if (p->m2m) { plat_imc_close(p->m2m); p->m2m = NULL; }
    plat_cha_shutter(cha, 1);
    return p;

fail:
    db_pool_free(p);
    return NULL;
}

void db_pool_free(db_pool_t *p)
{
    if (!p) return;
    for (int k = 0; k < DB_BK_N; k++) { free(p->b[k].line); free(p->b[k].ci); }
    free(p->wchunk);
    free(p->excl);
    free(p->win);
    free(p->wp);
    if (p->imc) plat_imc_close(p->imc);
    if (p->m2m) plat_imc_close(p->m2m);
    plat_buf_free(&p->arena);
    free(p);
}

/* ------------------------------------------------------------------ takes -- */

long db_pool_list_lines(const db_pool_t *p, db_bucket_t bk)
{
    if (!p || (int)bk < 0 || (int)bk >= DB_BK_N) return -1;
    return p->b[(int)bk].n;
}

long db_pool_per_cha(const db_pool_t *p, db_bucket_t bk)
{
    if (!p || (int)bk < 0 || (int)bk >= DB_BK_N) return -1;
    return p->b[(int)bk].per_cha;
}

/*
 * The ring. A take that would run past the end RE-PERMUTES (groups, and within
 * groups -- never across them, which is what keeps every slice uniform), resets
 * the cursor, bumps the generation and raises recycled. It never hands out a
 * slice that straddles the wrap: such a slice would hold the same line twice
 * and every "each line read at most once per window" claim would be false.
 *
 * A want larger than the WHOLE list is refused. That is a different event: the
 * rung cannot be run in one window at all, and must be refused up front rather
 * than allowed to wrap quietly and report a rate it did not sustain.
 */
static int bucket_take(db_pool_t *p, int bi, long want, db_slice_t *out)
{
    if (!p || !out || bi < 0 || bi >= DB_BK_N || want <= 0) return -1;
    db_bk_t *b = &p->b[bi];
    if (want > b->n) return -1;

    if (b->cursor + want > b->n) {
        repermute(b, hi_mix64(&b->seed));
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

int db_pool_take_probe(db_pool_t *p, long want, db_slice_t *out)
{
    if (!p) return -1;
    const long w = db_round_down_mult(want, p->b[DB_BK_PROBE].stride);
    if (w <= 0) return -1;
    return bucket_take(p, DB_BK_PROBE, w, out);
}

int db_pool_take_press(db_pool_t *p, db_bucket_t bk, long want, int nworker,
                       db_slice_t *per_worker, db_slice_t *whole)
{
    if (!p || !per_worker || nworker <= 0) return -1;
    if ((int)bk != DB_BK_PRESS_SAME && (int)bk != DB_BK_PRESS_DIFF) return -1;

    /* Every worker gets the same number of lines AND the same number from
     * every member of C: round the take down to a multiple of nworker * |C|.
     * A worker whose shard is not a whole number of groups would carry a
     * slightly different CHA vector from its neighbour, which is exactly the
     * asymmetry G_CHA_UNIFORM exists to catch. */
    const long grain = (long)nworker * (long)p->b[(int)bk].stride;
    const long w     = db_round_down_mult(want, grain);
    if (w <= 0) return -1;

    db_slice_t all;
    if (bucket_take(p, (int)bk, w, &all) != 0) return -1;

    const long base_off = p->b[(int)bk].cursor - w;
    const long per      = w / nworker;
    long at = 0;
    for (int i = 0; i < nworker; i++) {
        per_worker[i].lines      = all.lines + at;
        per_worker[i].n          = per;
        per_worker[i].generation = all.generation;
        per_worker[i].id         = slice_id((int)bk, base_off + at, per,
                                            all.generation);
        at += per;
    }
    if (whole) *whole = all;
    return 0;
}

/* ---------------------------------------------------------- cell mechanics -- */

void db_pool_flush_slice(const db_slice_t *s)
{
    if (!s || !s->lines) return;
    for (long i = 0; i < s->n; i++)
        hi_flush_line((volatile void *)s->lines[i]);
    /* CLFLUSHOPT is ordered only by a store fence; without this the first
     * timed load can race the flush of its own line and read a hit. */
    _mm_sfence();
}

void db_pool_prewalk(db_pool_t *p)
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
}

int db_slice_disjoint(const db_slice_t *a, const db_slice_t *b)
{
    if (!a || !b || a->n <= 0 || b->n <= 0) return 1;
    /* A pointer-range test. Every entry of a bucket array is a distinct line
     * and the three arrays were proven pairwise line-disjoint at build time,
     * so two slices from this pool share a line if and only if their entry
     * ranges overlap inside one array. Valid only for slices this module
     * handed out. */
    uintptr_t a0 = (uintptr_t)a->lines, a1 = a0 + (uintptr_t)a->n * sizeof(*a->lines);
    uintptr_t b0 = (uintptr_t)b->lines, b1 = b0 + (uintptr_t)b->n * sizeof(*b->lines);
    return !(a0 < b1 && b0 < a1);
}

/* ------------------------------------------------------ address accessors -- */

uint64_t db_pool_pa_of(const db_pool_t *p, const volatile uint64_t *va)
{
    if (!p || !va) return 0;
    const char *v = (const char *)va;
    for (int i = 0; i < p->nwin_seen; i++) {
        if (!p->wp[i].keep) continue;
        const plat_chunk_t *ck = p->wp[i].ck;
        const char *b0 = (const char *)ck->virt;
        if (v >= b0 && v < b0 + ck->bytes)
            return ck->phys + (uint64_t)(v - b0);
    }
    return 0;
}

int db_pool_cha_of(const db_pool_t *p, const volatile uint64_t *va)
{
    if (!p || !va) return -1;
    const char *v = (const char *)va;
    for (int i = 0; i < p->nwin_seen; i++) {
        if (!p->wp[i].keep) continue;
        const plat_chunk_t *ck = p->wp[i].ck;
        const char *b0 = (const char *)ck->virt;
        if (v >= b0 && v < b0 + ck->bytes)
            return plat_addr_cha_of(&p->wp[i].map, ck->phys + (uint64_t)(v - b0));
    }
    return -1;
}

long db_pool_slice_cha_hist(const db_pool_t *p, const db_slice_t *s,
                            long *hist, int n)
{
    if (!p || !s || !s->lines || !hist || n < p->cset.n) return -1;
    memset(hist, 0, (size_t)n * sizeof(*hist));
    long outside = 0;
    for (long i = 0; i < s->n; i++) {
        int cha = db_pool_cha_of(p, s->lines[i]);
        int ci  = (cha >= 0 && cha < PLAT_CHA_MAX) ? p->cidx[cha] : -1;
        if (ci < 0) outside++;
        else        hist[ci]++;
    }
    return outside;
}

/* ------------------------------------------------------------ accessors --- */

int      db_pool_generation(const db_pool_t *p)    { return p ? p->generation : 0; }
int      db_pool_recycled(const db_pool_t *p)      { return p ? p->recycled : 0; }
uint64_t db_pool_window_set_id(const db_pool_t *p) { return p ? p->window_set_id : 0; }
int      db_pool_nwindows(const db_pool_t *p)      { return p ? p->nwin_keep : 0; }
int      db_pool_nwindows_seen(const db_pool_t *p) { return p ? p->nwin_seen : 0; }
unsigned db_pool_gate_flags(const db_pool_t *p)    { return p ? p->gates : 0; }
unsigned db_pool_window_drop_reasons(const db_pool_t *p)
{
    return p ? p->wdrop : 0;
}
long     db_pool_skipped_cha(const db_pool_t *p)   { return p ? p->skipped_cha : 0; }
long     db_pool_skipped_imc(const db_pool_t *p)   { return p ? p->skipped_imc : 0; }
uint64_t db_pool_arena_bytes(const db_pool_t *p)
{
    return p ? (uint64_t)p->arena.bytes : 0;
}

const db_window_t *db_pool_window(const db_pool_t *p, int i)
{
    if (!p || i < 0 || i >= p->nwin_seen) return NULL;
    return &p->win[i];
}

const db_cha_set_t *db_pool_cha_set(const db_pool_t *p)
{
    return p ? &p->cset : NULL;
}
