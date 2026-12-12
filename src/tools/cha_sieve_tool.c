/**
 * File: src/tools/cha_sieve_tool.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   bin/cha_sieve -- the CHA-sieve pipeline of
 *   doc/specs/done/2026-08-21-cha-sieve-ds.zh.md §4. Given one victim line X it
 *   tries to assemble a group of lines that share X's CHA slice and X's
 *   local-SF set, and it delivers the ONE thing the method can honestly
 *   produce: `k`, the 1-based load of a walk that first moved a hardware
 *   oracle watching X.
 *
 *   IT PRODUCES NO MEASUREMENT DATA, which is why it lives in src/tools/ and
 *   not in src/experiments/. Its output is a pool file that an experiment
 *   (the twin, doc/specs/done/2026-08-21-sf-evict-ack-ds.zh.md) reads as input.
 *
 *   THE PIPELINE (spec §4), one call per invocation:
 *
 *     1. allocate pool_raw: one or more 1 GiB hugetlb pages on --node,
 *        hard-fail if they are not there (no 2 MiB fallback -- a 2 MiB page
 *        holds 16 same-PA[16:6] lines, ~1 after the CHA hammer);
 *        pick X; hammer X with --victim-hammer-k -> cha_X.
 *     2. build the candidate list (--heur), hammer every candidate with
 *        --hammer-k, keep the ones whose CHA == cha_X    -> pool_cha.
 *     3. arm X's holder (--holder dev|host) and pick the matching oracle.
 *     4. walk pool_cha in a fresh random order --walk-reps times; each walk
 *        yields one k.
 *     5. optional --shrink: group-test the first k lines down to a fixed
 *        group (spec §3.5).
 *     6. write the run artifacts of spec §7.
 *
 *   WHAT IS DELIBERATELY NOT HERE: any PA->CHA or PA->SF-set formula. The
 *   CHA comes from a counter argmax, the set membership comes from the walk,
 *   and the PA[16:6] heuristic only ORDERS candidates. See spec §10 and the
 *   "Known blind spots" section of src/tools/README.md.
 *
 *   THE SET-HAMMER SEAM: `--heur set_hammer` is declared, validated and
 *   refused -- the per-line set classifier is being written separately. It
 *   has exactly ONE call site, build_candidates(), marked TODO(set-hammer).
 */

#include <immintrin.h>
#include <numa.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coherence/cha_sieve.h"
#include "coherence/line_state.h"      /* ls_settle_us -- the repo's one spin */
#include "device/avmm.h"
#include "device/clst_mon.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"

#define GIB          (1024ULL * 1024ULL * 1024ULL)
#define LINE         64ULL
#define MAX_PAGES    4
#define SLOT_TOR     0                 /* TOR_INSERTS.IA -- the hammer      */
#define SLOT_SFEV    1                 /* SF_EVICTION    -- the host oracle */
#define UM_SF_EVICTION 0x07            /* E|S|M, all three victim classes   */
#define MASK48       ((1ULL << 48) - 1)

/* ------------------------------------------------------------ PRNG ------- */
/* splitmix64, the same one src/re/re_cache_geom_probe.c uses. Deterministic
 * from a recorded seed, so a pool file can be rebuilt line for line. */
static uint64_t g_rng;
static void     rng_seed(uint64_t s) { g_rng = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next(void)
{
    uint64_t z = (g_rng += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
static void shuffle_int(int *a, int n)
{
    for (int i = n - 1; i > 0; i--) {
        int j = (int)(rng_next() % (uint64_t)(i + 1));
        int t = a[i]; a[i] = a[j]; a[j] = t;
    }
}

/* ------------------------------------------------------------ config ---- */

enum { HEUR_PA16_6 = 0, HEUR_NONE, HEUR_SET_HAMMER };
enum { HOLD_DEV = 0, HOLD_HOST };
enum { HSTATE_E = 0, HSTATE_M };

typedef struct {
    const char *bdf;
    int         node;             /* NUMA node of pool_raw AND of X         */
    int         pages;            /* 1 GiB pages in pool_raw                */
    int         victim_index;     /* X = page 0, line #victim_index         */
    int         hammer_cpu;       /* hammers here                           */
    int         probe_cpu;        /* walks here                             */
    int         holder_cpu;       /* --holder host: holds X here            */
    int         hammer_k;         /* candidates                             */
    int         victim_hammer_k;  /* X itself                               */
    const char *heur_s;
    int         sample;           /* --heur none: candidates per page       */
    const char *holder_s;
    const char *hstate_s;         /* --holder host: E (load) or M (store)   */
    int         settle_us;
    int         walk_reps;
    long long   seed;             /* 0 = the fixed default, still recorded  */
    int         max_cand;         /* 0 = walk all of pool_cha               */
    int         shrink;
    int         chunks;
    int         shrink_reps;
    int         final_reps;
    /* resolved */
    int         heur, holder, hstate;
} cfg_t;

/* --------------------------------------------------------- the oracle --- */
/*
 * "Is X still tracked?" as a monotone counter. Device holder: the H2D snoops
 * CLST sees, hardware-filtered to X's 64 B. Host holder: SF_EVICTION at
 * cha_X.
 *
 * The host reader costs ~64 preads because plat_pmon_cha has no single-CHA
 * read -- so the walk gets ONE oracle read per load instead of a spin. That
 * is fine and it is not a compromise on the answer: SF_EVICTION is a CHA-
 * internal event with no link round trip to wait for, so it is already
 * counted by the time the load retires. The CLST oracle is an atomic load and
 * does spin.
 */
typedef struct {
    int         host;             /* 1 = SF_EVICTION, 0 = CLST      */
    clst_mon_t *clst;
    plat_cha_t *cha;
    int         sock, cha_x;
} oracle_ctx_t;

static uint64_t oracle_read(void *v)
{
    oracle_ctx_t *o = (oracle_ctx_t *)v;
    if (!o->host) return o->clst ? clst_mon_snoops(o->clst) : 0;
    uint64_t col[PLAT_CHA_MAX];
    plat_cha_snap_slot(o->cha, o->sock, SLOT_SFEV, col);
    return (o->cha_x >= 0 && o->cha_x < PLAT_CHA_MAX) ? (col[o->cha_x] & MASK48) : 0;
}

/* --------------------------------------------------- the host holder ---- */
/*
 * A thread that OWNS X on its own core for the whole run. It exists as a
 * thread rather than as a one-shot cross-core load because an idle core sheds
 * clean lines: after `arm` it spins on _mm_pause() -- awake, and never
 * touching X again, which is what the spec's "之后不碰" requires.
 */
typedef struct {
    int                 cpu;
    volatile uint64_t  *line;
    int                 state;    /* HSTATE_E | HSTATE_M */
    volatile int        arm_seq;
    volatile int        ack_seq;
    volatile int        stop;
    int                 pin_ok;
    uint64_t            sink;
} holder_thr_t;

static void *holder_main(void *arg)
{
    holder_thr_t *H = (holder_thr_t *)arg;
    H->pin_ok = (plat_cpu_pin(H->cpu) == 0);
    int last = 0;
    while (!H->stop) {
        if (H->arm_seq != last) {
            last = H->arm_seq;
            __sync_synchronize();
            if (H->state == HSTATE_M) *H->line = 0x5AC0FFEEULL;   /* -> M */
            else                       H->sink += *H->line;       /* -> E */
            _mm_mfence();
            __sync_synchronize();
            H->ack_seq = last;
        }
        for (int i = 0; i < 256; i++) _mm_pause();
    }
    return NULL;
}

/* ------------------------------------------------------ pool_raw map ---- */

typedef struct {
    plat_buf_t buf;
    uint64_t   page_pa[MAX_PAGES];
    void      *page_va[MAX_PAGES];
    int        npages;
} pool_raw_t;

static uint64_t pa_of_va(const plat_buf_t *b, const void *va)
{
    for (size_t i = 0; i < b->nchunks; i++) {
        const char *cv = (const char *)b->chunks[i].virt;
        if ((const char *)va >= cv && (const char *)va < cv + b->chunks[i].bytes)
            return b->chunks[i].phys + (uint64_t)((const char *)va - cv);
    }
    return 0;
}

static void *va_of_pa(const pool_raw_t *p, uint64_t pa)
{
    for (int i = 0; i < p->npages; i++)
        if (pa >= p->page_pa[i] && pa < p->page_pa[i] + GIB)
            return (char *)p->page_va[i] + (size_t)(pa - p->page_pa[i]);
    return NULL;
}

/* ---------------------------------------------------- stage 2: pool ----- */
/*
 * The candidate list, BEFORE any hammer. Three modes, one call site.
 *
 *   pa16_6      the spec's heuristic: the 8192 lines of each page that share
 *               PA[16:6] with X. A GUESS, imported from another SKU (K25),
 *               used only to order candidates -- if it is wrong the walk
 *               finds no k and the run reports H-B, it does not report a
 *               wrong set.
 *   none        the H-B fallback: a deterministic --sample-sized spread over
 *               the whole page, no assumption about which PA bits matter.
 *   set_hammer  TODO(set-hammer): the per-line set classifier. Not written
 *               yet -- see the file header. It refuses instead of silently
 *               degrading to pa16_6, because a run whose pool was built by a
 *               different rule than its manifest claims is unreadable.
 */
static int build_candidates(const cfg_t *c, const pool_raw_t *p, uint64_t pa_x,
                            uint64_t *out, int max)
{
    int n = 0;

    if (c->heur == HEUR_SET_HAMMER) {
        fprintf(stderr,
                "REFUSED: --heur set_hammer is not implemented yet.\n"
                "  The per-line set classifier is being written separately; "
                "this tool has one\n"
                "  call site for it, marked TODO(set-hammer) in "
                "build_candidates().\n"
                "  Use --heur pa16_6 (the spec's heuristic) or --heur none "
                "(the H-B fallback).\n");
        return -1;
    }

    for (int i = 0; i < p->npages; i++) {
        if (c->heur == HEUR_PA16_6) {
            int got = cha_sieve_heur_pa16_6(pa_x, p->page_pa[i], (size_t)GIB,
                                            out + n, max - n);
            if (got < 0) return -1;
            n += got;
            continue;
        }
        /* HEUR_NONE: idx_j = (start + j*step) mod 2^24 with an ODD step, so
         * the sample is distinct, deterministic and spread over the page
         * without materialising 16 M indices. */
        const uint64_t total = GIB / LINE;
        const uint64_t step  = (rng_next() | 1ULL);
        const uint64_t start = rng_next() % total;
        for (int j = 0; j < c->sample; j++) {
            if (n >= max) return -1;
            uint64_t idx = (start + (uint64_t)j * step) % total;
            uint64_t pa  = p->page_pa[i] + idx * LINE;
            if (pa == (pa_x & ~(LINE - 1))) continue;   /* X is never a candidate */
            out[n++] = pa;
        }
    }
    return n;
}

/* ------------------------------------------------------------- holder --- */

typedef struct {
    const cfg_t   *c;
    tgen_handle_t *tg;
    holder_thr_t  *hthr;
    volatile void *x;
    uint64_t       pa_x;
    void         **lines;   /* scratch for one_walk, |pool_cha| entries */
} holder_t;

/* Flush X, then install it in the holder. Every walk needs this again: a walk
 * that found k EVICTED X, so the next walk would start with nothing to lose. */
static int holder_arm(const holder_t *h)
{
    _mm_clflush((void *)h->x);
    _mm_mfence();
    ls_settle_us((unsigned)h->c->settle_us);

    if (h->c->holder == HOLD_DEV) {
        tgen_status_t st;
        if (tgen_run_read(h->tg, h->pa_x, 1, (uint32_t)LINE,
                          TGEN_HINT_RD_OWNED, 0, &st) != 0) {
            fprintf(stderr, "tgen_run_read(RD_OWNED) failed at pa 0x%llx\n",
                    (unsigned long long)h->pa_x);
            return -1;
        }
    } else {
        int want = h->hthr->arm_seq + 1;
        h->hthr->arm_seq = want;
        __sync_synchronize();
        for (int spin = 0; spin < 1000000 && h->hthr->ack_seq != want; spin++)
            ls_settle_us(1);
        if (h->hthr->ack_seq != want) {
            fprintf(stderr, "host holder did not ack the arm\n");
            return -1;
        }
    }
    ls_settle_us((unsigned)h->c->settle_us);
    return 0;
}

/* ------------------------------------------------------------- walks ---- */

/* One walk over @order (indices into @pool_va). Returns k (-1 = no k) and the
 * oracle delta. Arms the holder first. */
static int one_walk(const holder_t *h, void **pool_va, const int *order, int n,
                    oracle_ctx_t *oc, void **lines, uint64_t *out_delta)
{
    for (int i = 0; i < n; i++) lines[i] = pool_va[order[i]];

    if (holder_arm(h) != 0) return -2;

    cha_sieve_walk_cfg_t wc = {
        .lines = lines, .n = n, .oracle = oracle_read, .octx = oc,
        .settle_us = (unsigned)h->c->settle_us,
    };
    cha_sieve_walk_res_t wr;
    if (cha_sieve_walk(&wc, &wr) != 0) return -2;
    if (out_delta) *out_delta = wr.o_end - wr.o0;
    return wr.k;
}

/* ------------------------------------------------------------ shrink ---- */
/*
 * Group testing (Vila et al., S&P 2019) with >= ways+1 chunks, spec §3.5.
 * If the SF's replacement is random there is no 1-minimal group at all and
 * this converges on a soft boundary -- which is reported as shrink_soft, not
 * as a way count.
 */
static int shrink_group(const holder_t *h, void **pool_va, int *G, int gn,
                        oracle_ctx_t *oc, FILE *csv, int *out_soft)
{
    const cfg_t *c = h->c;
    int round = 0;

    for (;;) {
        int C = c->chunks > 25 ? c->chunks : 25;
        if (C > gn) C = gn;
        if (C < 2) break;

        int *tag = (int *)malloc((size_t)gn * sizeof(int));
        int *sub = (int *)malloc((size_t)gn * sizeof(int));
        if (!tag || !sub) { free(tag); free(sub); break; }
        for (int i = 0; i < gn; i++) tag[i] = i % C;
        shuffle_int(tag, gn);

        int removed_any = 0;
        round++;
        for (int q = 0; q < C && !removed_any; q++) {
            int sn = 0;
            for (int i = 0; i < gn; i++) if (tag[i] != q) sub[sn++] = G[i];
            if (sn < 2) continue;

            int hits = 0;
            for (int r = 0; r < c->shrink_reps; r++) {
                shuffle_int(sub, sn);
                uint64_t d = 0;
                int k = one_walk(h, pool_va, sub, sn, oc, h->lines, &d);
                if (k > 0) hits++;
            }
            int pct = (100 * hits) / (c->shrink_reps > 0 ? c->shrink_reps : 1);
            if (csv) fprintf(csv, "%d,%d,%d,%d,%d\n", round, q,
                             pct == 100 ? 1 : 0, pct, pct == 100 ? sn : gn);
            if (pct == 100) {
                memcpy(G, sub, (size_t)sn * sizeof(int));
                gn = sn;
                removed_any = 1;
            }
        }
        free(tag); free(sub);
        if (!removed_any) break;
    }

    /* final verification */
    int hits = 0;
    for (int r = 0; r < c->final_reps; r++) {
        shuffle_int(G, gn);
        uint64_t d = 0;
        int k = one_walk(h, pool_va, G, gn, oc, h->lines, &d);
        if (k > 0) hits++;
    }
    int pct = (100 * hits) / (c->final_reps > 0 ? c->final_reps : 1);
    if (csv) fprintf(csv, "%d,%d,%d,%d,%d\n", round + 1, -1, 0, pct, gn);
    if (out_soft) *out_soft = (pct < 100);
    return gn;
}

/* -------------------------------------------------------------- main ---- */

static int parse_kw(const char *s, const char *const *names, int n)
{
    for (int i = 0; i < n; i++) if (s && strcmp(s, names[i]) == 0) return i;
    return -1;
}

int main(int argc, char **argv)
{
    static const char *const HEUR_NAMES[]  = { "pa16_6", "none", "set_hammer" };
    static const char *const HOLD_NAMES[]  = { "dev", "host" };
    static const char *const STATE_NAMES[] = { "E", "M" };

    cfg_t cfg = {
        .bdf = PLAT_DEFAULT_BDF, .node = 1, .pages = 1, .victim_index = 0,
        .hammer_cpu = 32, .probe_cpu = 36, .holder_cpu = 40,
        .hammer_k = 64, .victim_hammer_k = 512,
        .heur_s = "pa16_6", .sample = 65536,
        .holder_s = "dev", .hstate_s = "E",
        .settle_us = 5, .walk_reps = 5, .seed = 0x5EEDC4A5, .max_cand = 0,
        .shrink = 0, .chunks = 25, .shrink_reps = 3, .final_reps = 5,
    };

    const plat_opt_t opts[] = {
        { "bdf",             PLAT_OPT_STR, &cfg.bdf,             "device BDF (--holder dev only)" },
        { "node",            PLAT_OPT_INT, &cfg.node,            "NUMA node of pool_raw and X" },
        { "pages",           PLAT_OPT_INT, &cfg.pages,           "1 GiB pages in pool_raw (1..4)" },
        { "victim-index",    PLAT_OPT_INT, &cfg.victim_index,    "X = line #N of page 0" },
        { "hammer-cpu",      PLAT_OPT_INT, &cfg.hammer_cpu,      "cpu that hammers" },
        { "probe-cpu",       PLAT_OPT_INT, &cfg.probe_cpu,       "cpu that walks" },
        { "holder-cpu",      PLAT_OPT_INT, &cfg.holder_cpu,      "cpu that holds X (--holder host)" },
        { "hammer-k",        PLAT_OPT_INT, &cfg.hammer_k,        "hammer iterations per candidate" },
        { "victim-hammer-k", PLAT_OPT_INT, &cfg.victim_hammer_k, "hammer iterations for X itself" },
        { "heur",            PLAT_OPT_STR, &cfg.heur_s,          "pa16_6 | none | set_hammer" },
        { "sample",          PLAT_OPT_INT, &cfg.sample,          "--heur none: candidates per page" },
        { "holder",          PLAT_OPT_STR, &cfg.holder_s,        "dev | host" },
        { "hold-state",      PLAT_OPT_STR, &cfg.hstate_s,        "--holder host: E (load) | M (store)" },
        { "settle-us",       PLAT_OPT_INT, &cfg.settle_us,       "per-step oracle budget, us" },
        { "walk-reps",       PLAT_OPT_INT, &cfg.walk_reps,       "walks, each in a fresh order" },
        { "seed",            PLAT_OPT_U64, &cfg.seed,            "PRNG seed (recorded in the manifest)" },
        { "max-cand",        PLAT_OPT_INT, &cfg.max_cand,        "walk at most N of pool_cha (0 = all)" },
        { "shrink",          PLAT_OPT_FLAG,&cfg.shrink,          "group-test the first k lines down" },
        { "chunks",          PLAT_OPT_INT, &cfg.chunks,          "--shrink: chunks per round (>= ways+1)" },
        { "shrink-reps",     PLAT_OPT_INT, &cfg.shrink_reps,     "--shrink: reps per chunk test" },
        { "final-reps",      PLAT_OPT_INT, &cfg.final_reps,      "--shrink: reps of the final check" },
        { NULL, 0, NULL, NULL }
    };

    /* need_bar is an INPUT to exp_init, so it has to be settled before the
     * option table is walked. Same hand-scan idiom as
     * sf_knee_lifetime_clst_probe.c: a typo degrades to the STRICT setting
     * (BAR required), i.e. it refuses rather than measuring. */
    int argv_host_holder = 0;
    for (int i = 1; i + 1 < argc; i++)
        if (strcmp(argv[i], "--holder") == 0 && strcmp(argv[i + 1], "host") == 0)
            argv_host_holder = 1;

    const plat_pre_cfg_t PRE = {
        .need_root = 1, .need_msr = 1, .need_bar = !argv_host_holder,
        .bdf = NULL, .unfreeze_pmon = 1,
    };
    exp_ctx_t *ctx = exp_init(argc, argv, "cha_sieve",
                              "build a group of lines sharing one CHA and one "
                              "local-SF set with a victim line X",
                              opts, &PRE);
    if (!ctx) return 1;
    plat_report_kv_bool(ctx->rep, "preflight_need_bar", PRE.need_bar);

    cfg.heur   = parse_kw(cfg.heur_s,   HEUR_NAMES,  3);
    cfg.holder = parse_kw(cfg.holder_s, HOLD_NAMES,  2);
    cfg.hstate = parse_kw(cfg.hstate_s, STATE_NAMES, 2);

    if (cfg.heur < 0)   { fprintf(stderr, "REFUSED: bad --heur\n");       return exp_finish(ctx) ? 1 : 2; }
    if (cfg.holder < 0) { fprintf(stderr, "REFUSED: bad --holder\n");     return exp_finish(ctx) ? 1 : 2; }
    if (cfg.hstate < 0) { fprintf(stderr, "REFUSED: bad --hold-state\n"); return exp_finish(ctx) ? 1 : 2; }
    if (argv_host_holder != (cfg.holder == HOLD_HOST)) {
        fprintf(stderr, "REFUSED: the tokens `--holder host` are in argv but the "
                "parser did not read them as the option\n"
                "  (they landed in a value slot). The preflight BAR requirement "
                "and the run mode now disagree.\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.heur == HEUR_SET_HAMMER) {           /* refuse in --dry-run too */
        (void)build_candidates(&cfg, NULL, 0, NULL, 0);
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.pages < 1 || cfg.pages > MAX_PAGES) {
        fprintf(stderr, "REFUSED: --pages must be 1..%d\n", MAX_PAGES);
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.hammer_k < 4 || cfg.victim_hammer_k < 4) {
        fprintf(stderr, "REFUSED: a hammer under 4 iterations cannot clear its own gate\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.walk_reps < 1 || cfg.walk_reps > 64) {
        fprintf(stderr, "REFUSED: --walk-reps must be 1..64\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.settle_us < 1) {
        fprintf(stderr, "REFUSED: --settle-us must be >= 1\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if ((uint64_t)cfg.victim_index * LINE + LINE > GIB) {
        fprintf(stderr, "REFUSED: --victim-index is outside page 0\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.heur == HEUR_NONE && (cfg.sample < 1 || cfg.sample > (1 << 17))) {
        fprintf(stderr, "REFUSED: --sample must be 1..131072\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.shrink && cfg.chunks < 2) {
        fprintf(stderr, "REFUSED: --chunks must be >= 2\n");
        return exp_finish(ctx) ? 1 : 2;
    }

    rng_seed((uint64_t)cfg.seed);
    plat_report_kv(ctx->rep, "page", "%s", plat_page_name(PLAT_PAGE_1G));
    plat_report_kv(ctx->rep, "heur_resolved", "%s", HEUR_NAMES[cfg.heur]);
    plat_report_kv(ctx->rep, "holder_resolved", "%s", HOLD_NAMES[cfg.holder]);

    const int cand_cap = cfg.pages * (cfg.heur == HEUR_PA16_6 ? 8192 : cfg.sample);

    plat_report_say(ctx->rep,
        "cha_sieve: node %d, %d x 1 GiB page(s), X = line %d of page 0\n"
        "  heur %s (cap %d candidates), holder %s%s, hammer k=%d (X: k=%d)\n"
        "  walk %d x settle %d us, cpus hammer/probe/holder = %d/%d/%d, seed 0x%llx\n",
        cfg.node, cfg.pages, cfg.victim_index,
        HEUR_NAMES[cfg.heur], cand_cap, HOLD_NAMES[cfg.holder],
        cfg.holder == HOLD_HOST ? (cfg.hstate == HSTATE_M ? " (M)" : " (E)") : "",
        cfg.hammer_k, cfg.victim_hammer_k,
        cfg.walk_reps, cfg.settle_us,
        cfg.hammer_cpu, cfg.probe_cpu, cfg.holder_cpu,
        (unsigned long long)cfg.seed);

    if (ctx->dry_run) {
        plat_report_say(ctx->rep, "dry run: no allocation, no hammer, no walk.\n");
        return exp_finish(ctx) ? 1 : 0;
    }

    /* ---- step 0: hygiene ------------------------------------------------ */
    int hdm_node = -1;
    if (hdm_discover(&hdm_node) == 0 && hdm_node == cfg.node) {
        fprintf(stderr, "REFUSED: --node %d is the device's HDM node. This tool "
                "never sets target_hdm,\n  and an HDM PA driven with "
                "target_hdm=0 wedges the DCOH MSHR (power cycle only).\n",
                cfg.node);
        return exp_finish(ctx) ? 1 : 2;
    }
    long long msr_1a4_before = plat_cpu_prefetch_read(cfg.hammer_cpu);
    plat_report_kv_int(ctx->rep, "msr_1a4_before_run", msr_1a4_before);
    plat_cpu_prefetch_off(cfg.hammer_cpu);       /* restored by exp_finish/atexit */
    plat_cpu_prefetch_off(cfg.probe_cpu);
    if (cfg.holder == HOLD_HOST) plat_cpu_prefetch_off(cfg.holder_cpu);

    /* SNC changes 16-vs-32 CHAs per cluster, so the pool file is not portable
     * across it. Derived, not guessed: nodes that own CPUs, over packages. */
    int cpu_nodes = 0, pkgs = 0;
    if (numa_available() >= 0) {
        struct bitmask *bm = numa_allocate_cpumask();
        for (int n = 0; n <= numa_max_node(); n++) {
            if (numa_node_to_cpus(n, bm) != 0) continue;
            for (unsigned i = 0; i < bm->size; i++)
                if (numa_bitmask_isbitset(bm, i)) { cpu_nodes++; break; }
        }
        numa_free_cpumask(bm);
        pkgs = plat_cpu_pkg(cfg.hammer_cpu) + 1;   /* lower bound, 2S here */
        if (pkgs < 2) pkgs = 2;
    }
    plat_report_kv_bool(ctx->rep, "snc_on", cpu_nodes > pkgs);
    plat_report_kv_int(ctx->rep, "numa_cpu_nodes", cpu_nodes);

    /* ---- step 1: pool_raw, X, cha_X ------------------------------------- */
    pool_raw_t p;
    memset(&p, 0, sizeof(p));
    if (plat_buf_alloc(&p.buf, (size_t)cfg.pages * GIB, cfg.node, PLAT_PAGE_1G) != 0) {
        fprintf(stderr, "REFUSED: no %d x 1 GiB hugetlb page on node %d. This "
                "tool does NOT fall back to 2 MiB\n  (a 2 MiB page holds 16 "
                "same-PA[16:6] lines, ~1 after the CHA hammer -- spec §3.1).\n",
                cfg.pages, cfg.node);
        return exp_finish(ctx) ? 1 : 2;
    }
    p.npages = cfg.pages;
    for (int i = 0; i < p.npages; i++) {
        p.page_va[i] = (char *)p.buf.base + (size_t)i * GIB;
        p.page_pa[i] = pa_of_va(&p.buf, p.page_va[i]);
        if (!p.page_pa[i] || (p.page_pa[i] & (GIB - 1))) {
            fprintf(stderr, "REFUSED: page %d is not 1 GiB-aligned in PA "
                    "(0x%llx)\n", i, (unsigned long long)p.page_pa[i]);
            plat_buf_free(&p.buf);
            return exp_finish(ctx) ? 1 : 2;
        }
    }

    volatile uint64_t *x_va = (volatile uint64_t *)
        ((char *)p.page_va[0] + (size_t)cfg.victim_index * LINE);
    const uint64_t pa_x = p.page_pa[0] + (uint64_t)cfg.victim_index * LINE;

    plat_cha_t *cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!cha) {
        fprintf(stderr, "plat_cha_open failed (root? msr module?)\n");
        plat_buf_free(&p.buf);
        return exp_finish(ctx) ? 1 : 2;
    }
    const plat_cha_evt_t EVTS[2] = {
        { "tor_ia",   CHA_EV_TOR_INSERTS,  TOR_UMASK_IA,
          (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
        { "sf_evict", CHA_EV_SF_EVICTION,  UM_SF_EVICTION, 0 },
    };
    if (plat_cha_program(cha, EVTS, 2) < 0) {
        fprintf(stderr, "plat_cha_program failed\n");
        plat_cha_close(cha); plat_buf_free(&p.buf);
        return exp_finish(ctx) ? 1 : 2;
    }
    const int sock = plat_cpu_pkg(cfg.hammer_cpu);

    uint64_t xbest = 0, xsecond = 0;
    int cha_x = cha_sieve_hammer(cha, sock, SLOT_TOR, cfg.hammer_cpu,
                                 x_va, cfg.victim_hammer_k, &xbest, &xsecond);
    int s1_x = (cha_x >= 0);
    plat_report_say(ctx->rep,
        "X: pa 0x%llx -> CHA S%dC%d (best %llu, second %llu, k=%d)\n",
        (unsigned long long)pa_x, sock, cha_x,
        (unsigned long long)xbest, (unsigned long long)xsecond,
        cfg.victim_hammer_k);
    plat_report_kv(ctx->rep, "pa_X", "0x%llx", (unsigned long long)pa_x);
    plat_report_kv_int(ctx->rep, "cha_X", cha_x);
    plat_report_kv_int(ctx->rep, "hammer_sock", sock);
    plat_report_kv_int(ctx->rep, "seed", (long long)cfg.seed);

    if (!s1_x) {
        fprintf(stderr, "REFUSED: the hammer could not localize X (S1). "
                "Are the prefetchers off (MSR 0x1a4 = 0x2f)?\n");
        plat_cha_close(cha); plat_buf_free(&p.buf);
        return exp_finish(ctx) ? 1 : 2;
    }

    /* ---- step 2: candidates -> pool_cha --------------------------------- */
    uint64_t *cand = (uint64_t *)malloc((size_t)cand_cap * sizeof(uint64_t));
    uint64_t *pool = (uint64_t *)malloc((size_t)cand_cap * sizeof(uint64_t));
    void    **pva  = (void **)   malloc((size_t)cand_cap * sizeof(void *));
    if (!cand || !pool || !pva) {
        fprintf(stderr, "out of memory for the candidate arrays\n");
        free(cand); free(pool); free(pva);
        plat_cha_close(cha); plat_buf_free(&p.buf);
        return exp_finish(ctx) ? 1 : 2;
    }
    int ncand = build_candidates(&cfg, &p, pa_x, cand, cand_cap);
    if (ncand < 0) {
        free(cand); free(pool); free(pva);
        plat_cha_close(cha); plat_buf_free(&p.buf);
        return exp_finish(ctx) ? 1 : 2;
    }

    FILE *fh = plat_report_raw(ctx->rep, "pool_heur.csv");
    if (fh) fprintf(fh, "idx,pa,cha,best,second\n");
    int npool = 0, ndiscard = 0;
    for (int i = 0; i < ncand; i++) {
        volatile void *va = va_of_pa(&p, cand[i]);
        if (!va) continue;
        uint64_t b = 0, s = 0;
        int c = cha_sieve_hammer(cha, sock, SLOT_TOR, i == 0 ? cfg.hammer_cpu : -1,
                                 va, cfg.hammer_k, &b, &s);
        if (fh) fprintf(fh, "%d,0x%llx,%d,%llu,%llu\n", i,
                        (unsigned long long)cand[i], c,
                        (unsigned long long)b, (unsigned long long)s);
        if (c < 0) { ndiscard++; continue; }
        if (c != cha_x) continue;
        pool[npool] = cand[i];
        pva[npool]  = (void *)va;
        npool++;
    }
    const int s1 = (ncand > 0) && ((100 * ndiscard) / ncand <= 20);
    const int s2 = (npool >= 64);

    if (cfg.max_cand > 0 && npool > cfg.max_cand) npool = cfg.max_cand;

    FILE *fc = plat_report_raw(ctx->rep, "pool_cha.csv");
    if (fc) {
        fprintf(fc, "idx,pa\n");
        for (int i = 0; i < npool; i++)
            fprintf(fc, "%d,0x%llx\n", i, (unsigned long long)pool[i]);
    }
    plat_report_say(ctx->rep,
        "pool_heur %d -> pool_cha %d on CHA S%dC%d (%d discarded by S1, %d%%)\n",
        ncand, npool, sock, cha_x, ndiscard,
        ncand ? (100 * ndiscard) / ncand : 0);
    plat_report_kv_int(ctx->rep, "pool_heur_n", ncand);
    plat_report_kv_int(ctx->rep, "pool_cha_n", npool);
    plat_report_kv_int(ctx->rep, "hammer_discarded", ndiscard);

    if (npool < 2) {
        fprintf(stderr, "REFUSED: pool_cha has %d line(s) -- nothing to walk. "
                "S2 fallback: --pages 2.\n", npool);
        free(cand); free(pool); free(pva);
        plat_cha_close(cha); plat_buf_free(&p.buf);
        return exp_finish(ctx) ? 1 : 2;
    }

    /* ---- step 3: the holder and its oracle ------------------------------ */
    tgen_handle_t tg;
    memset(&tg, 0, sizeof(tg));
    clst_mon_t   *mon  = NULL;
    holder_thr_t  hthr;
    pthread_t     hpth;
    int           have_tg = 0, have_thr = 0;
    oracle_ctx_t  oc = { .host = (cfg.holder == HOLD_HOST), .clst = NULL,
                         .cha = cha, .sock = sock, .cha_x = cha_x };

    if (cfg.holder == HOLD_DEV) {
        struct avmm_mem m;
        uint64_t rtl = 0;
        if (avmm_mem_open(&m, cfg.bdf, TGEN_BAR_IDX, 0) == 0) {
            avmm_mem_read64(&m, TIMESTAMP_OFFSET, &rtl);
            avmm_mem_close(&m);
        }
        plat_report_kv(ctx->rep, "rtl_timestamp", "0x%llx", (unsigned long long)rtl);

        if (tgen_open(&tg, cfg.bdf) != 0) {
            fprintf(stderr, "tgen_open(%s) failed -- BAR armed? "
                    "(setpci -s %s COMMAND=0x006)\n", cfg.bdf, cfg.bdf);
            free(cand); free(pool); free(pva);
            plat_cha_close(cha); plat_buf_free(&p.buf);
            return exp_finish(ctx) ? 1 : 2;
        }
        have_tg = 1;
        clst_mon_cfg_t mc = { .bdf = cfg.bdf, .filter_addr = pa_x,
                              .filter_size = LINE, .filter_noise = 1 };
        mon = clst_mon_start(&mc);
        if (!mon) {
            fprintf(stderr, "clst_mon_start failed (another monitor running?)\n");
            tgen_close(&tg);
            free(cand); free(pool); free(pva);
            plat_cha_close(cha); plat_buf_free(&p.buf);
            return exp_finish(ctx) ? 1 : 2;
        }
        oc.clst = mon;
    } else {
        plat_report_kv(ctx->rep, "rtl_timestamp", "n/a");
        memset(&hthr, 0, sizeof(hthr));
        hthr.cpu = cfg.holder_cpu; hthr.line = x_va; hthr.state = cfg.hstate;
        if (pthread_create(&hpth, NULL, holder_main, &hthr) != 0) {
            fprintf(stderr, "holder thread failed to start\n");
            free(cand); free(pool); free(pva);
            plat_cha_close(cha); plat_buf_free(&p.buf);
            return exp_finish(ctx) ? 1 : 2;
        }
        have_thr = 1;
    }

    plat_cpu_pin(cfg.probe_cpu);          /* the walk runs here from now on */
    plat_cha_shutter(cha, 0);             /* SF_EVICTION must be counting   */

    holder_t hold = { .c = &cfg, .tg = &tg, .hthr = &hthr, .x = x_va,
                      .pa_x = pa_x, .lines = NULL };

    /* S3: with the holder armed and nobody walking, the oracle must not move
     * over the same wall time a walk takes. */
    int s3 = 0;
    if (holder_arm(&hold) == 0) {
        uint64_t q0 = oracle_read(&oc);
        ls_settle_us((unsigned)(cfg.settle_us * npool));
        uint64_t q1 = oracle_read(&oc);
        s3 = (q1 == q0);
        if (!s3)
            fprintf(stderr, "WARN S3: the oracle moved %llu while idle -- "
                    "somebody else is touching this SF.\n",
                    (unsigned long long)(q1 - q0));
    }

    /* ---- step 4: the walks ---------------------------------------------- */
    int *order = (int *)malloc((size_t)npool * sizeof(int));
    int *kv    = (int *)malloc((size_t)cfg.walk_reps * sizeof(int));
    uint64_t *dv = (uint64_t *)malloc((size_t)cfg.walk_reps * sizeof(uint64_t));
    int *first_at = (int *)malloc((size_t)npool * sizeof(int));
    int *best_order = (int *)malloc((size_t)npool * sizeof(int));
    void **lines = (void **)malloc((size_t)npool * sizeof(void *));
    if (!order || !kv || !dv || !first_at || !best_order || !lines) {
        fprintf(stderr, "out of memory for the walk arrays\n");
        goto cleanup;
    }
    for (int i = 0; i < npool; i++) first_at[i] = -1;
    hold.lines = lines;

    int best_k = -1;
    for (int r = 0; r < cfg.walk_reps; r++) {
        for (int i = 0; i < npool; i++) order[i] = i;
        const uint64_t wseed = g_rng;      /* the state this order came from */
        shuffle_int(order, npool);
        uint64_t d = 0;
        int k = one_walk(&hold, pva, order, npool, &oc, lines, &d);
        kv[r] = k; dv[r] = d;
        { char key[32]; snprintf(key, sizeof(key), "seed_walk_%d", r);
          plat_report_kv(ctx->rep, key, "0x%llx", (unsigned long long)wseed); }
        plat_report_say(ctx->rep, "walk %d: k = %d, oracle delta %llu\n",
                        r, k, (unsigned long long)d);
        if (k > 0) {
            for (int i = 0; i < k; i++)
                if (first_at[order[i]] < 0) first_at[order[i]] = i + 1;
            if (best_k < 0) {
                best_k = k;
                for (int i = 0; i < k; i++) best_order[i] = order[i];
            }
        }
    }

    int s4 = 1;
    for (int r = 0; r < cfg.walk_reps; r++) if (kv[r] <= 0) s4 = 0;
    const int kspread = cha_sieve_k_spread(kv, cfg.walk_reps);
    const int s5 = (kspread >= 0 && kspread <= 4);
    const int gates = cha_sieve_gate_flags(s1 && s1_x, s2, s3, s4, s5);

    FILE *fs = plat_report_raw(ctx->rep, "pool_set.csv");
    if (fs) {
        fprintf(fs, "idx,pa,first_walk_pos\n");
        for (int i = 0; i < npool; i++)
            if (first_at[i] > 0)
                fprintf(fs, "%d,0x%llx,%d\n", i,
                        (unsigned long long)pool[i], first_at[i]);
    }

    plat_report_csv_header(ctx->rep,
        "walk_rep,holder,pool_cha_n,k,oracle_delta,k_spread,gate_flags");
    for (int r = 0; r < cfg.walk_reps; r++)
        plat_report_csv_row(ctx->rep, "%d,%s,%d,%d,%llu,%d,%d",
                            r, HOLD_NAMES[cfg.holder], npool, kv[r],
                            (unsigned long long)dv[r], kspread, gates);

    /* ---- step 5: optional shrink ---------------------------------------- */
    if (cfg.shrink && best_k > 1) {
        FILE *fsh = plat_report_raw(ctx->rep, "shrink.csv");
        if (fsh) fprintf(fsh, "round,chunk,removed,evict_pct,n_after\n");
        int soft = 0;
        int gn = shrink_group(&hold, pva, best_order, best_k, &oc, fsh, &soft);
        plat_report_say(ctx->rep, "shrink: |G| %d -> %d%s\n",
                        best_k, gn, soft ? "  (shrink_soft: < 100% final)" : "");
        plat_report_kv_int(ctx->rep, "shrink_n", gn);
        plat_report_kv_bool(ctx->rep, "shrink_soft", soft);
    }

    /* ---- step 6: the verdict -------------------------------------------- */
    plat_report_say(ctx->rep,
        "gates: S1 %s  S2 %s  S3 %s  S4 %s  S5 %s   (flags %d)\n"
        "k:", (s1 && s1_x) ? "ok" : "FAIL", s2 ? "ok" : "FAIL",
        s3 ? "ok" : "FAIL", s4 ? "ok" : "FAIL", s5 ? "ok" : "FAIL", gates);
    for (int r = 0; r < cfg.walk_reps; r++)
        plat_report_say(ctx->rep, " %d", kv[r]);
    plat_report_say(ctx->rep, "   (spread %d)\n", kspread);
    if (!s4)
        plat_report_say(ctx->rep,
            "H-B: a walk over the whole pool never moved the oracle. The set "
            "index holds bits outside PA[16:6];\n"
            "     retry with --heur none, and record the failure in "
            "doc/opened_issues/cha_sieve/.\n");
    plat_report_kv_int(ctx->rep, "gate_flags", gates);
    plat_report_kv_int(ctx->rep, "k_spread", kspread);

cleanup:
    free(order); free(kv); free(dv); free(first_at); free(best_order); free(lines);
    plat_cha_shutter(cha, 1);
    if (have_thr) { hthr.stop = 1; pthread_join(hpth, NULL); }
    if (mon) clst_mon_stop(mon);
    if (have_tg) tgen_close(&tg);
    free(cand); free(pool); free(pva);
    plat_cha_close(cha);
    plat_buf_free(&p.buf);
    return exp_finish(ctx) ? 1 : 0;
}
