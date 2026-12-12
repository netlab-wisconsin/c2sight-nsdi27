/* tl_dcache.c — the logical device cache and its unbounded transaction
 * generations (ds 2026-09-08-track-less-trace-sim s3.5, plan Task 7).
 *
 * Layer 1, the logical cache: sets*ways tags, LRU, replacement decided at
 * ISSUE time.  A tag carries the id of its CURRENT generation.
 * Layer 2, the generations: one heap record per not-yet-finished fill /
 * upgrade / eviction, held in an open-addressing hash keyed by gen_id
 * (ids run 1,2,3,... and are never reused).  Nothing here bounds their
 * number -- that is the "ideal unlimited transient/writeback storage" of
 * ds s3.5, and it is why a generation outlives the tag that spawned it.
 *
 * The two rules that make a late fill safe:
 *   - a tag is replaced NOW; the old generation only learns about it
 *     (EVICTING, or evict_after_ready when its fill has not landed),
 *   - fill_done never re-inserts a tag, so it can never revive a line that
 *     replacement or a host invalidation has already taken out.
 *
 * LRU stamps are refreshed on a hit and on an allocation only.  A state
 * change (set_state) and a fill completion are not accesses and do not
 * touch recency. */
#include <stdlib.h>
#include <string.h>
#include "tl_dcache.h"

typedef struct {
    uint64_t    line;
    uint64_t    gen;        /* current generation of this tag */
    uint64_t    lru_stamp;  /* larger = more recently used */
    tl_dstate_t state;      /* I while the tag's fill is still pending */
    int         valid;
} tl_tag_t;

/* deleted-slot marker; never dereferenced, only compared */
static tl_gen_t tl_gen_tomb_obj;
#define TL_GEN_TOMB (&tl_gen_tomb_obj)

struct tl_dcache {
    uint64_t   sets;        /* power of two */
    uint64_t   ways;
    uint64_t   seed;        /* kept for the random-replacement sensitivity arm (D14) */
    uint64_t   lru_clock;
    uint64_t   next_gen;
    uint64_t   tags_live;
    tl_tag_t  *tags;        /* sets * ways, set-major */
    tl_gen_t **gslot;       /* NULL = empty, TL_GEN_TOMB = deleted */
    uint64_t   gcap;        /* power of two */
    uint64_t   glive;       /* generation records held */
    uint64_t   gused;       /* glive + tombstones */
};

/* splitmix64 finaliser: sequential gen_ids must spread over the slots */
static uint64_t tl_mix64(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static uint64_t set_index(const tl_dcache_t *c, uint64_t line)
{
    return (line / TL_LINE_BYTES) & (c->sets - 1);
}

static tl_gen_t *gen_get(const tl_dcache_t *c, uint64_t id)
{
    uint64_t mask = c->gcap - 1;
    uint64_t i = tl_mix64(id) & mask;
    for (uint64_t n = 0; n <= mask; n++) {
        tl_gen_t *g = c->gslot[i];
        if (g == NULL) return NULL;                 /* empty slot ends the probe */
        if (g != TL_GEN_TOMB && g->gen_id == id) return g;
        i = (i + 1) & mask;
    }
    return NULL;
}

static int gen_grow(tl_dcache_t *c)
{
    uint64_t ncap = c->gcap;
    /* load factor 3/4, written without the *3 / *4 products so a huge table
     * cannot overflow the comparison (gcap is a power of two >= 64). */
    while (c->glive + 1 >= ncap - ncap / 4) ncap *= 2;
    tl_gen_t **nt = calloc((size_t)ncap, sizeof *nt);
    if (!nt) return -1;
    uint64_t mask = ncap - 1;
    for (uint64_t k = 0; k < c->gcap; k++) {
        tl_gen_t *g = c->gslot[k];
        if (g == NULL || g == TL_GEN_TOMB) continue;
        uint64_t i = tl_mix64(g->gen_id) & mask;
        while (nt[i] != NULL) i = (i + 1) & mask;
        nt[i] = g;
    }
    free(c->gslot);
    c->gslot = nt;
    c->gcap  = ncap;
    c->gused = c->glive;
    return 0;
}

static int gen_insert(tl_dcache_t *c, tl_gen_t *g)
{
    if (c->gused + 1 >= c->gcap - c->gcap / 4 && gen_grow(c) != 0) return -1;
    uint64_t mask = c->gcap - 1;
    uint64_t i = tl_mix64(g->gen_id) & mask;
    while (c->gslot[i] != NULL && c->gslot[i] != TL_GEN_TOMB) i = (i + 1) & mask;
    if (c->gslot[i] == NULL) c->gused++;
    c->gslot[i] = g;
    c->glive++;
    return 0;
}

tl_dcache_t *tl_dcache_new(uint64_t cache_bytes, uint32_t ways, uint64_t seed)
{
    if (ways == 0 || cache_bytes == 0 || cache_bytes % TL_LINE_BYTES != 0) return NULL;
    uint64_t lines = cache_bytes / TL_LINE_BYTES;
    if (lines % ways != 0) return NULL;
    uint64_t sets = lines / ways;
    if (sets == 0 || (sets & (sets - 1)) != 0) return NULL;   /* sets must be a power of two */

    tl_dcache_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->sets = sets;
    c->ways = ways;
    c->seed = seed;
    c->next_gen = 1;                                          /* 0 is "no generation" */
    c->tags = calloc((size_t)(sets * ways), sizeof *c->tags);
    c->gcap = 64;
    c->gslot = calloc((size_t)c->gcap, sizeof *c->gslot);
    if (!c->tags || !c->gslot) { tl_dcache_free(c); return NULL; }
    return c;
}

void tl_dcache_free(tl_dcache_t *c)
{
    if (!c) return;
    if (c->gslot) {
        for (uint64_t k = 0; k < c->gcap; k++) {
            tl_gen_t *g = c->gslot[k];
            if (g != NULL && g != TL_GEN_TOMB) free(g);
        }
        free(c->gslot);
    }
    free(c->tags);
    free(c);
}

static tl_tag_t *tag_find(tl_dcache_t *c, uint64_t line)
{
    tl_tag_t *set = c->tags + set_index(c, line) * c->ways;
    for (uint64_t w = 0; w < c->ways; w++)
        if (set[w].valid && set[w].line == line) return &set[w];
    return NULL;
}

int tl_dcache_lookup(tl_dcache_t *c, uint64_t line, tl_dc_hit_t *out)
{
    if (out) { out->gen = 0; out->state = TL_DST_I; out->pending = 0; }
    if (!c) return 0;
    tl_tag_t *t = tag_find(c, line);
    if (!t) return 0;
    t->lru_stamp = ++c->lru_clock;
    if (out) {
        const tl_gen_t *g = gen_get(c, t->gen);
        out->gen     = t->gen;
        out->state   = t->state;
        out->pending = (g != NULL && g->phase == TL_GEN_FILLING);
    }
    return 1;
}

int tl_dcache_peek(const tl_dcache_t *c, uint64_t line, tl_dc_hit_t *out)
{
    if (out) { out->gen = 0; out->state = TL_DST_I; out->pending = 0; }
    if (!c) return 0;
    const tl_tag_t *t = tag_find((tl_dcache_t *)(uintptr_t)c, line);
    if (!t) return 0;
    if (out) {
        const tl_gen_t *g = gen_get((tl_dcache_t *)(uintptr_t)c, t->gen);
        out->gen     = t->gen;
        out->state   = t->state;
        out->pending = (g != NULL && g->phase == TL_GEN_FILLING);
    }
    return 1;
}

uint64_t tl_dcache_alloc(tl_dcache_t *c, uint64_t line, tl_dstate_t target, tl_dc_victim_t *victim)
{
    /* zeroed = no victim; the caller must read that off victim->gen, because
     * line 0 is an ordinary line and is a legal victim (see the header). */
    if (victim) memset(victim, 0, sizeof *victim);
    if (!c) return 0;

    /* the generation record first: nothing about the cache is disturbed if it fails */
    tl_gen_t *g = calloc(1, sizeof *g);
    if (!g) return 0;
    g->gen_id = c->next_gen;
    g->line   = line;
    g->phase  = TL_GEN_FILLING;
    g->target = target;
    if (gen_insert(c, g) != 0) { free(g); return 0; }
    c->next_gen++;

    tl_tag_t *set = c->tags + set_index(c, line) * c->ways;
    tl_tag_t *t = NULL;
    int keep_state = 0;

    for (uint64_t w = 0; w < c->ways; w++)          /* an upgrade on a line already held */
        if (set[w].valid && set[w].line == line) { t = &set[w]; keep_state = 1; break; }
    if (!t)
        for (uint64_t w = 0; w < c->ways; w++)      /* a free way */
            if (!set[w].valid) { t = &set[w]; c->tags_live++; break; }
    if (!t) {                                       /* full set: the LRU way loses its tag now */
        t = &set[0];
        for (uint64_t w = 1; w < c->ways; w++)
            if (set[w].lru_stamp < t->lru_stamp) t = &set[w];
        tl_gen_t *vg = gen_get(c, t->gen);
        int vpending = (vg != NULL && vg->phase == TL_GEN_FILLING);
        if (victim) {
            victim->line    = t->line;
            victim->state   = t->state;
            victim->gen     = t->gen;
            victim->pending = vpending;
        }
        if (vg) {
            if (vpending) {                         /* evict once the fill lands (ds s3.5) */
                vg->evict_after_ready = 1;
                vg->evict_as = vg->target;
            } else {
                vg->phase = TL_GEN_EVICTING;
                vg->evict_as = t->state;
            }
        }
    }

    t->valid = 1;
    t->line  = line;
    t->gen   = g->gen_id;
    if (!keep_state) t->state = TL_DST_I;           /* no permission until the fill lands */
    t->lru_stamp = ++c->lru_clock;
    return g->gen_id;
}

int tl_dcache_fill_done(tl_dcache_t *c, uint64_t gen, tl_tick_t now)
{
    if (!c) return 0;
    tl_gen_t *g = gen_get(c, gen);
    if (!g || g->phase != TL_GEN_FILLING) return 0; /* released, or already reclaimed */
    g->phase = TL_GEN_READY;
    g->ready_tick = now;
    /* grant the permission only while this generation still owns the tag; a
     * generation whose tag was replaced (evict_after_ready) still completes. */
    tl_tag_t *t = tag_find(c, g->line);
    if (t && t->gen == gen) t->state = g->target;
    return 1;
}

int tl_dcache_set_state(tl_dcache_t *c, uint64_t gen, tl_dstate_t st)
{
    if (!c) return 0;
    tl_gen_t *g = gen_get(c, gen);
    if (!g) return 0;
    tl_tag_t *t = tag_find(c, g->line);
    if (!t || t->gen != gen) return 0;
    t->state = st;
    return 1;
}

tl_dstate_t tl_dcache_invalidate(tl_dcache_t *c, uint64_t line, uint64_t gen)
{
    if (!c) return TL_DST_I;
    tl_tag_t *t = tag_find(c, line);
    if (!t || t->gen != gen) return TL_DST_I;
    tl_dstate_t st = t->state;
    t->valid = 0;
    t->line = 0;
    t->gen = 0;
    t->state = TL_DST_I;
    t->lru_stamp = 0;
    c->tags_live--;
    /* a fill still in flight for this generation must not come back as data:
     * the generation leaves FILLING, so fill_done drops it. */
    tl_gen_t *g = gen_get(c, gen);
    if (g && g->phase == TL_GEN_FILLING) g->phase = TL_GEN_EVICTING;
    return st;
}

tl_gen_t *tl_dcache_gen(tl_dcache_t *c, uint64_t gen)
{
    return c ? gen_get(c, gen) : NULL;
}

void tl_dcache_gen_release(tl_dcache_t *c, uint64_t gen)
{
    if (!c) return;
    uint64_t mask = c->gcap - 1;
    uint64_t i = tl_mix64(gen) & mask;
    for (uint64_t n = 0; n <= mask; n++) {
        tl_gen_t *g = c->gslot[i];
        if (g == NULL) return;
        if (g != TL_GEN_TOMB && g->gen_id == gen) {
            /* A resident tag reaches its state only through this record
             * (set_state / fill_done take a gen_id, not a line), so releasing
             * it under a live tag would strand that tag: E->M would stop
             * landing and its eviction would be reported clean.  Keep it. */
            const tl_tag_t *t = tag_find(c, g->line);
            if (t && t->gen == gen) return;
            g->phase = TL_GEN_DEAD;
            free(g);
            c->gslot[i] = TL_GEN_TOMB;              /* gused stays: the slot is not empty */
            c->glive--;
            return;
        }
        i = (i + 1) & mask;
    }
}

uint64_t tl_dcache_tags_live(const tl_dcache_t *c)      { return c ? c->tags_live : 0; }
uint64_t tl_dcache_gens_live(const tl_dcache_t *c)      { return c ? c->glive : 0; }
uint64_t tl_dcache_capacity_tags(const tl_dcache_t *c)  { return c ? c->sets * c->ways : 0; }
