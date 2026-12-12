/**
 * File: src/coherence/hi_lists.c
 * Author: Peichen Guo
 * Description:
 *   The ldir_sf_busy address lists -- contract, rationale and the design-spec
 *   pointers are in include/coherence/hi_lists.h.  PURE: no hardware, no
 *   globals, no allocation.
 *
 *   WHY THIS ENUMERATES DIRECTLY INSTEAD OF CALLING cha_sieve_enumerate().
 *   ds §8 puts this file "on top of cha_sieve_enumerate", and that is where
 *   the enumeration belongs whenever the target is ONE (cha, set) pair -- it
 *   is the same predicate, it is already tested, and a second copy of it is
 *   the repo's standing nine-copies-of-the-CHA-block mistake.  But this
 *   experiment's buckets are BANDS: set_half is 1024 sets and K = 128 is 128
 *   of them, and cha_sieve_enumerate() pins exactly one set per call.  Reaching
 *   the same lines through it would mean 1024 calls per page with a rescan of
 *   the page inside each -- three orders of magnitude of wasted work, and a
 *   caller-side merge that is itself new code to get wrong.
 *
 *   So the SCAN is here and the VERIFICATION stays theirs: hi_lists_sample_idx()
 *   picks the lines and cha_sieve_verify() hammers them.  The predicate is not
 *   re-implemented either -- both files call plat_addr_cha_of() /
 *   plat_addr_set_of(), which is the one place the address decomposition
 *   lives.
 */

#include <stdio.h>
#include <string.h>

#include "coherence/hi_lists.h"
#include "coherence/hold_pool.h"   /* HOLD_POOL_L2_SET_CAP: ds §12's cap 2 */

#define HI_LISTS_LINE 64ull

/* splitmix64, the same stream hi_chain and congruent_pool use.  A local copy
 * of a 4-line PRNG is not the duplication the repo's rule is about -- the rule
 * is about percentile, affinity and counter code -- and importing hi_chain.h
 * here would drag an L3 header into L2. */
static uint64_t hl_mix64(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* Number of set-index bits the map verified, or 0. */
static int hl_set_bits(const plat_addr_map_t *m)
{
    uint32_t n = plat_addr_nsets(m);
    int      b = 0;
    while (n > 1) { n >>= 1; b++; }
    return b;
}

int hi_lists_filter_half(const plat_addr_map_t *m, int half,
                         int cha, hi_list_filter_t *out)
{
    if (!m || !out || cha < 0 || (half != 0 && half != 1)) return -1;
    int bits = hl_set_bits(m);
    if (bits < 1) return -1;              /* set range never verified */
    out->cha      = cha;
    out->set_mask = 1u << (bits - 1);     /* the TOP set bit = PA[set_hi] */
    out->set_val  = (uint32_t)half << (bits - 1);
    return 0;
}

int hi_lists_filter_band(const plat_addr_map_t *m, uint32_t k, uint32_t band,
                         int cha, hi_list_filter_t *out)
{
    if (!m || !out || cha < 0 || k == 0 || (k & (k - 1))) return -1;
    uint32_t nsets = plat_addr_nsets(m);
    if (nsets == 0 || k > nsets) return -1;
    uint32_t nbands = nsets / k;
    if (band >= nbands) return -1;
    out->cha      = cha;
    /* Pin the HIGH bits, leave the low log2(k) free: the band is k ADJACENT
     * sets, which is what makes K a continuous dose axis (ds §12) rather than
     * k scattered ones. */
    out->set_mask = (nsets - k) & (nsets - 1);
    out->set_val  = (band * k) & out->set_mask;
    return 0;
}

int hi_lists_filter_band_half(const plat_addr_map_t *m, uint32_t k,
                              uint32_t band, int half, int cha,
                              hi_list_filter_t *out)
{
    if (!m || !out || cha < 0 || (half != 0 && half != 1)) return -1;
    if (k == 0 || (k & (k - 1))) return -1;
    uint32_t nsets = plat_addr_nsets(m);
    int bits = hl_set_bits(m);
    if (nsets == 0 || bits < 1) return -1;
    uint32_t hbit = 1u << (bits - 1);        /* the top set bit = the half   */
    if (k > hbit) return -1;                 /* the band must fit in a half  */
    if (band >= hbit / k) return -1;
    out->cha = cha;
    /* The half's bit, plus the band's high bits WITHIN the half.  (hbit - k)
     * is the mask of the free-in-a-half bits above log2(k), which is exactly
     * hi_lists_filter_band()'s mask restricted to the half. */
    out->set_mask = hbit | (hbit - k);
    out->set_val  = ((uint32_t)half << (bits - 1)) | ((band * k) & (hbit - k));
    return 0;
}

int hi_lists_filter_band_half_bits(const plat_addr_map_t *m, uint32_t k,
                                   uint32_t band, int half, uint32_t allow,
                                   int cha, hi_list_filter_t *out)
{
    if (!m || !out || cha < 0 || (half != 0 && half != 1)) return -1;
    if (k == 0 || (k & (k - 1))) return -1;
    uint32_t nsets = plat_addr_nsets(m);
    int bits = hl_set_bits(m);
    if (nsets == 0 || bits < 1) return -1;
    uint32_t hbit = 1u << (bits - 1);        /* the top set bit = the half   */
    uint32_t sub  = hbit - 1u;               /* every bit BELOW the half     */
    if (k > hbit) return -1;                 /* the band must fit in a half  */
    if (allow == 0) allow = ~0u;             /* 0 = every bit (the old form) */
    allow &= sub;

    /* Free the log2(k) LOWEST allowed bits.  Taking the lowest keeps the band
     * as compact in address space as the constraint permits, and makes
     * @allow == every-bit reproduce hi_lists_filter_band_half() exactly. */
    uint32_t want = 0, free_mask = 0;
    for (uint32_t t = k; t > 1; t >>= 1) want++;
    for (uint32_t b = 1; b && want; b <<= 1) {
        if (b > sub) break;
        if (allow & b) { free_mask |= b; want--; }
    }
    if (want) return -1;                     /* @allow cannot supply log2(k) */

    uint32_t pinned = sub & ~free_mask;      /* below the half, not free     */
    /* @band names a combination of the PINNED sub-half bits, so deposit its
     * bits into those positions in ascending order.  With the old form's
     * contiguous free_mask this is the plain (band * k) the caller expects. */
    uint32_t val = 0, src = band;
    for (uint32_t b = 1; b && b <= sub; b <<= 1) {
        if (!(pinned & b)) continue;
        if (src & 1u) val |= b;
        src >>= 1;
    }
    if (src) return -1;                      /* @band does not fit           */

    out->cha      = cha;
    out->set_mask = hbit | pinned;
    out->set_val  = ((uint32_t)half << (bits - 1)) | val;
    return 0;
}

long hi_lists_enum(const plat_addr_map_t *m,
                   const hi_list_chunk_t *chunks, int nchunks,
                   const hi_list_filter_t *f,
                   volatile uint64_t **out, long max,
                   long *skipped_unmapped)
{
    if (skipped_unmapped) *skipped_unmapped = 0;
    if (!m || !chunks || nchunks < 0 || !f || f->cha < 0) return -1;
    if (out && max < 0) return -1;
    /* A band over an unverified set field would silently match every line, so
     * the list would be a whole-slice list wearing a band's name. */
    if (f->set_mask && plat_addr_nsets(m) == 0) return -1;

    long n = 0, skipped = 0;
    for (int c = 0; c < nchunks; c++) {
        const hi_list_chunk_t *ch = &chunks[c];
        if (!ch->bytes) continue;
        for (uint64_t off = 0; off + HI_LISTS_LINE <= ch->bytes;
             off += HI_LISTS_LINE) {
            uint64_t pa = ch->phys + off;
            int cha = plat_addr_cha_of(m, pa);
            if (cha < 0) { skipped++; continue; }   /* NEVER guessed */
            if (cha != f->cha) continue;
            if (f->set_mask) {
                uint32_t set = plat_addr_set_of(m, pa);
                if (set == 0xFFFFFFFFu) { skipped++; continue; }
                if ((set & f->set_mask) != f->set_val) continue;
            }
            if (out && n < max)
                out[n] = (volatile uint64_t *)((const char *)ch->virt + off);
            n++;
        }
    }
    if (skipped_unmapped) *skipped_unmapped = skipped;
    return n;
}

/* THE HISTOGRAM TAKES THE CHUNK LIST BACK, and that is not an oversight: a
 * set index is a function of the PHYSICAL address, the list carries VIRTUAL
 * ones, and the only pure translation between them is the chunk list that
 * produced the list in the first place.  The alternative -- handing this
 * module a pagemap reader -- would end its purity and with it the synthetic-map
 * unit test that is the only gate on a wrong-bucket list. */
long hi_lists_set_hist_chunks(const plat_addr_map_t *m,
                              const hi_list_chunk_t *chunks, int nchunks,
                              volatile uint64_t *const *lines, long n,
                              const hi_list_filter_t *f,
                              uint32_t *hist, long nhist, uint32_t *maxcount)
{
    if (maxcount) *maxcount = 0;
    if (!m || !f || !chunks || nchunks < 0 || n < 0) return -1;
    if (n && !lines) return -1;
    if (hist && nhist > 0) memset(hist, 0, (size_t)nhist * sizeof *hist);

    int      bits  = hl_set_bits(m);
    if (bits < 1) return -1;
    uint32_t free_mask = (uint32_t)((1u << bits) - 1) & ~f->set_mask;
    /* The band-relative index: the free set bits, packed down to 0. */
    int shift = 0;
    while (shift < bits && !((free_mask >> shift) & 1u)) shift++;

    long distinct = 0;
    for (long i = 0; i < n; i++) {
        const char *va = (const char *)lines[i];
        uint64_t    pa = 0;
        int         found = 0;
        for (int c = 0; c < nchunks && !found; c++) {
            const char *b = (const char *)chunks[c].virt;
            if (va >= b && (uint64_t)(va - b) < chunks[c].bytes) {
                pa = chunks[c].phys + (uint64_t)(va - b);
                found = 1;
            }
        }
        if (!found) return -1;            /* a line from another buffer */
        uint32_t set = plat_addr_set_of(m, pa);
        if (set == 0xFFFFFFFFu) return -1;
        uint32_t rel = (set & free_mask) >> shift;
        if (hist && (long)rel < nhist) {
            if (hist[rel] == 0) distinct++;
            hist[rel]++;
            if (maxcount && hist[rel] > *maxcount) *maxcount = hist[rel];
        } else if (!hist) {
            /* No array: the caller only wants the max, so count on the fly is
             * impossible -- say so rather than returning a wrong max. */
            return -1;
        }
    }
    return distinct;
}

long hi_lists_sample_idx(long n, long min_n, uint64_t seed,
                         long *out, long max)
{
    if (n <= 0 || !out || max <= 0) return -1;
    if (min_n < 1) min_n = 1;
    long want = n / 100;                    /* 1 % ... */
    if (want < min_n) want = min_n;         /* ... or min_n, whichever is more */
    if (want > n)   want = n;
    if (want > max) want = max;

    /* SPREAD, NOT CLUSTERED: one draw from each of `want` equal strata.  A
     * uniform draw would leave gaps, and the failure this check exists to
     * catch -- a hugepage whose base_cha the high table got wrong -- is
     * LOCALISED to a run of the list, so a sample that misses a stratum
     * misses exactly that. */
    uint64_t s = seed ? seed : 1;
    for (long i = 0; i < want; i++) {
        long lo = n * i / want;
        long hi = n * (i + 1) / want;
        if (hi <= lo) hi = lo + 1;
        if (hi > n)   hi = n;
        out[i] = lo + (long)(hl_mix64(&s) % (uint64_t)(hi - lo));
    }
    return want;
}

int hi_lists_budget_check(const hi_lists_budget_t *b, char *why, size_t nwhy)
{
    if (why && nwhy) why[0] = '\0';
    if (!b) return -1;
    if (b->k_sets == 0) return 0;            /* not a band: nothing to check */

    int sf_budget = b->sf_set_budget > 0 ? b->sf_set_budget
                                         : HI_LISTS_SF_SET_BUDGET;
    int l2_cap    = b->l2_set_cap    > 0 ? b->l2_set_cap
                                         : HOLD_POOL_L2_SET_CAP;
    uint32_t k = b->k_sets;

    /* ds §12 constraint 1: LIVE private-cache lines per set, summed over every
     * role, against the SF's 25 ways.
     *
     * A BOUNDED pressure (flush / CleanEvict) contributes its IN-FLIGHT lines
     * and not its arena: it releases each line as it takes it, which is the
     * whole reason `alloc` is allowed inside the probe's own sets at all.
     *
     * HOW MUCH TO CHARGE IT, and why it is a min of two bounds.  ds §12 names
     * "at most 2 lines per set per core" -- the per-core outstanding-miss
     * bound.  Summed over a pool that size it can exceed what the UNBOUNDED
     * variant would be charged, which would make `flush` look worse than
     * `victim` and invert the reason flush exists; and it cannot be reached
     * anyway, because a pool's few in-flight lines cannot all sit in one set
     * of a K-set band at once.  So the charge is the SMALLER of the two
     * bounds: the per-core estimate, and the arena's own per-set share, which
     * a bounded pool can never exceed because its live lines are a subset of
     * the arena.  With ds §12's own worked numbers (K = 128, arena 8
     * lines/set, 8 pool cores) that gives 8, which is the figure the spec's
     * example uses.
     *
     * IT IS AN ESTIMATE EITHER WAY.  The measured witness that the footprint
     * stayed bounded is G1 -- the probe's forward count -- not this
     * arithmetic; this only decides whether the cell is allowed to start. */
    long ring_per_set  = (b->ring_lines  + (long)k - 1) / (long)k;
    long arena_per_set = (b->arena_lines + (long)k - 1) / (long)k;
    if (b->press_bounded) {
        long inflight = 2L * (b->press_cores > 0 ? b->press_cores : 1);
        if (inflight < arena_per_set) arena_per_set = inflight;
    }
    long live = ring_per_set + arena_per_set;
    if (live > sf_budget) {
        if (why) snprintf(why, nwhy,
            "ds §12.1: %ld live lines per set (ring %ld + pressure %ld) over "
            "the %d-entry budget for K=%u sets",
            live, ring_per_set, arena_per_set, sf_budget, k);
        return -1;
    }

    /* ds §12 constraint 2, THE L2 NESTING TRAP: the L2 set index is the same
     * PA[16:6] the SF set index is, so a band is also k sets of a 16-way L2 in
     * EVERY core.  A holder asked to keep more than l2_cap lines of one set
     * evicts its own lines out of its L2, the SF entries vanish with them, and
     * the fill silently stops growing -- a flat curve that reads exactly like
     * the negative result this experiment is hoping for. */
    if (b->holder_cores > 0) {
        long per_core = (b->ring_lines + (long)k * b->holder_cores - 1)
                      / ((long)k * b->holder_cores);
        if (per_core > l2_cap) {
            if (why) snprintf(why, nwhy,
                "ds §12.2: %ld ring lines per set per holder core (K=%u, %d "
                "cores) over the %d-line L2 set cap",
                per_core, k, b->holder_cores, l2_cap);
            return -1;
        }
    }
    if (!b->press_bounded && b->press_cores > 0) {
        long per_core = (b->arena_lines + (long)k * b->press_cores - 1)
                      / ((long)k * b->press_cores);
        if (per_core > l2_cap) {
            if (why) snprintf(why, nwhy,
                "ds §12.2: %ld arena lines per set per pressure core (K=%u, "
                "%d cores) over the %d-line L2 set cap",
                per_core, k, b->press_cores, l2_cap);
            return -1;
        }
    }
    return 0;
}
