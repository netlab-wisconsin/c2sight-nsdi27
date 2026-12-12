/* tl_dcache.h — ds s3.5: TWO layers.
 *  logical cache : set-assoc tags (<= device_cache_bytes/64), LRU, decides
 *                  hit / target state / victim at ISSUE time.
 *  generations   : unbounded records of not-yet-finished fills / upgrades /
 *                  evictions.  A tag points at its CURRENT generation; a late
 *                  fill for an older generation is dropped (never revives). */
#ifndef TL_DCACHE_H
#define TL_DCACHE_H
#include "tl_types.h"

typedef enum { TL_GEN_FILLING = 0, TL_GEN_READY, TL_GEN_EVICTING, TL_GEN_DEAD } tl_gen_phase_t;

typedef struct {
    uint64_t gen_id, line;
    tl_gen_phase_t phase;
    tl_dstate_t target;          /* state the fill/upgrade will grant */
    tl_tick_t ready_tick;        /* valid when READY */
    uint64_t  n_waiters;         /* pending hits parked on this fill (engine keeps the list) */
    int       evict_after_ready; /* logical replacement chose this generation while FILLING */
    tl_dstate_t evict_as;        /* state to evict in, decided when eviction is spawned */
} tl_gen_t;

typedef struct {
    uint64_t line; tl_dstate_t state; uint64_t gen; int pending;   /* pending = fill not READY */
} tl_dc_victim_t;

typedef struct tl_dcache tl_dcache_t;

tl_dcache_t *tl_dcache_new(uint64_t cache_bytes, uint32_t ways, uint64_t seed);   /* sets = bytes/64/ways, power of two */
void         tl_dcache_free(tl_dcache_t *c);

/* Lookup at ISSUE time.  1 = tag present (out->gen / out->state / out->pending
 * filled, LRU touched), 0 = miss.  A pending tag is a hit whose data is not
 * ready: the caller parks on the generation (ds s3.5 pending_hit). */
typedef struct { uint64_t gen; tl_dstate_t state; int pending; } tl_dc_hit_t;
int  tl_dcache_lookup(tl_dcache_t *c, uint64_t line, tl_dc_hit_t *out);

/* Allocate a tag for @line with a NEW generation (returned).  If the set is
 * full, the LRU victim is reported in *victim (its generation is marked
 * EVICTING, or evict_after_ready=1 if still FILLING) and the tag is reused
 * NOW -- the new tag enters the logical cache immediately (ds s3.5).
 * TEST FOR A VICTIM WITH `victim->gen != 0`, NEVER WITH `victim->line != 0`:
 * generation ids start at 1, so gen==0 is the only sound "no victim" mark,
 * while line 0 is an ordinary cache line (TL_PMAP_IDENTITY maps logical 0 to
 * sim PA 0) and evicting it must still spawn its eviction.  All four fields
 * are zeroed when there is no victim.
 * Call it on a MISS.  On a line that is already resident it re-tags in place:
 * a new generation takes the tag, the state is kept, the old generation is
 * left behind with no tag (the engine, not this module, must release it), and
 * lookup reports the tag as pending until the new fill lands.  The upgrade
 * rows of the policy table therefore keep the existing generation
 * (upgrade=1, alloc=0) instead of calling this. */
/* The same answer as tl_dcache_lookup WITHOUT touching LRU: for bookkeeping
 * checks ("does this transaction still own the tag?"), where making an
 * about-to-die line the most recently used one would change replacement. */
int  tl_dcache_peek(const tl_dcache_t *c, uint64_t line, tl_dc_hit_t *out);

uint64_t tl_dcache_alloc(tl_dcache_t *c, uint64_t line, tl_dstate_t target, tl_dc_victim_t *victim /* victim->gen==0 if none */);

/* Fill arrived for @gen at @now: 1 = the generation moved FILLING -> READY.
 * The permission is granted to the tag only while this generation still owns
 * it; a generation whose tag was taken by replacement (evict_after_ready)
 * still completes and still returns 1, because its eviction may only be
 * spawned once the fill has landed (ds s3.5).
 * 0 = the generation is unknown (released), already READY, or left FILLING
 * because a host invalidation took the tag -- a late fill never re-installs a
 * tag.  Do NOT read a 0 as "no eviction to spawn": read evict_after_ready. */
int  tl_dcache_fill_done(tl_dcache_t *c, uint64_t gen, tl_tick_t now);
/* Local state change on a READY tag (E->M on a store, S->M after an upgrade).  0 if gen is stale. */
int  tl_dcache_set_state(tl_dcache_t *c, uint64_t gen, tl_dstate_t st);
/* Host recall / device eviction completed: drop the tag if @gen is current.
 * Returns the state the line had (I if nothing to drop).  A tag dropped while
 * its fill is still in flight leaves FILLING, so that fill is dropped too. */
tl_dstate_t tl_dcache_invalidate(tl_dcache_t *c, uint64_t line, uint64_t gen);
tl_gen_t *tl_dcache_gen(tl_dcache_t *c, uint64_t gen);                 /* NULL if unknown/dead */
/* phase -> DEAD, free.  IGNORED while @gen is still the current generation of a
 * live tag: set_state / fill_done reach the tag through the generation record,
 * so a resident tag must keep its record (gate 6 "every gen DEAD or
 * READY-resident").  Release it when the tag is gone -- after invalidate, or
 * after replacement reported it as a victim.  The returned tl_gen_t * dangles
 * from the moment a release actually frees it. */
void      tl_dcache_gen_release(tl_dcache_t *c, uint64_t gen);
/* accounting (ds s5.1 / gate 6) */
uint64_t tl_dcache_tags_live(const tl_dcache_t *c);
/* every generation record still held: FILLING + READY (tagless AND resident,
 * since a resident tag keeps its record) + EVICTING.  It is NOT the count of
 * unfinished transactions on its own -- subtract the resident ones, or count
 * them in the engine, before reporting "transient generations" (ds s3.5). */
uint64_t tl_dcache_gens_live(const tl_dcache_t *c);
uint64_t tl_dcache_capacity_tags(const tl_dcache_t *c);
#endif
