/**
 * File: include/coherence/hi_lists.h
 * Author: Peichen Guo
 * Description:
 *   THE ADDRESS LISTS of the ldir_sf_busy experiment: pick, out of ordinary
 *   hugepages, every 64 B line that homes to ONE CHA slice and lands inside a
 *   chosen BAND of snoop-filter sets -- then cut that list into the probe's
 *   ring and the pressure's arena.
 *
 *   Design spec (the methodology authority):
 *   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §3.1 (the three steps), §12
 *   (the same_set band and its three hard constraints), §8 (this file's
 *   place in the layering).
 *
 *   WHY THE EXPERIMENT NEEDS THIS AT ALL.  Every earlier pressure generator
 *   in this repo spreads its traffic over all 32 CHAs, because the PA->CHA
 *   hash spreads it: 83 GiB/s of it works out to one request per CHA per
 *   23 ns, and the snoop filter is then idle by any measure.  "Is a busy SF a
 *   bottleneck" cannot be asked of an idle SF.  So the traffic has to be
 *   AIMED, and aiming it means enumerating the lines that land where you want
 *   them -- which is what this file does.
 *
 *   PURE, AND THAT IS THE POINT.  Nothing here dereferences the buffer, opens
 *   a counter, or touches hardware: it reads chunk descriptors (virt, phys,
 *   bytes) and calls plat_addr_cha_of() / plat_addr_set_of().  That is what
 *   lets tests/unit drive it with a synthetic map and a synthetic chunk list
 *   and check EXACT expected counts -- the only gate that catches "a plausible
 *   list for the wrong bucket", which no per-line hammer on the rig can.
 *
 *   ENUMERATION IS NOT EVIDENCE.  The map is a measured table, not a
 *   published hash, so every list this file produces must still be sampled
 *   and re-hammered on the real machine before it is used (ds §3.1 step 3,
 *   gate G7).  hi_lists_sample_idx() picks WHICH lines to re-check; the
 *   hammering itself is cha_sieve_verify()'s job and stays out of here so
 *   this module keeps no hardware dependency.
 *
 *   NO EXTRAPOLATION, INHERITED.  plat_addr_cha_of() returns -1 for a PA
 *   whose bits the map never identified.  Such a line is SKIPPED and COUNTED,
 *   never guessed at: a guessed slice puts a foreign line in the list, which
 *   dilutes the concentration the whole experiment rests on and shows up
 *   nowhere.
 *
 *   THE SET FIELD IS THE MAP'S, NOT OURS.  Bands are expressed in SET-INDEX
 *   space -- bit k of a mask is PA bit set_lo + k -- exactly as in
 *   plat_walk.h, and for the same reason: the map owns where the set field
 *   sits, and a second encoding of that is a second thing to get wrong.
 */

#ifndef COHERENCE_HI_LISTS_H
#define COHERENCE_HI_LISTS_H

#include <stddef.h>
#include <stdint.h>

#include "platform/plat_addr_map.h"

/* One physically-contiguous run, in the neutral form this module takes.  It
 * mirrors bw_chunk_t (include/bandwidth/bw_alloc.h) and plat_chunk_t
 * (include/platform/plat_mem.h) field for field WITHOUT depending on either,
 * so the L2 module does not drag an allocator -- and so a unit test can hand
 * it a chunk whose `virt` is a fake pointer that is never dereferenced. */
typedef struct {
    const void *virt;
    uint64_t    phys;
    uint64_t    bytes;
} hi_list_chunk_t;

/* The bucket a list is aimed at: one CHA, and a band of sets.
 *   set_mask == 0                     the whole slice, any set
 *   set_mask == nsets - 1             one exact set
 *   set_mask == 1 << (nbits - 1)      one HALF of the sets   (ds §3.1)
 *   set_mask == (nsets - K) & (nsets-1)  a band of K adjacent sets (ds §12) */
typedef struct {
    int      cha;
    uint32_t set_mask;
    uint32_t set_val;
} hi_list_filter_t;

/* ds §3.1: probe + holder live in set_half 0, pressure in set_half 1, so an
 * `alloc` pressure's capacity victims can never evict a line the probe is
 * about to read.  G1 (the forward witness) is what proves the separation held.
 */
#define HI_LISTS_SET_HALF_PROBE 0
#define HI_LISTS_SET_HALF_PRESS 1

/* ds §12 constraint 1.  One SF set holds 25 entries on this part (measured
 * per-set, doc/opened_issues/spr_pa_mapping_and_llc_sf_sharing.md §7.1d; the
 * capacity method says 24).  20 is the budget for LIVE private-cache lines of
 * one set across every role, leaving five ways of headroom -- above it the
 * band stops being a queueing experiment and becomes an eviction one, which
 * is a different experiment with its own document. */
#define HI_LISTS_SF_SET_BUDGET 20

/* Build the filter for one half of the set space.  Returns -1 when the map's
 * set range was never verified (nsets == 0) or @half is not 0/1: a half-set
 * band over a guessed set field is the one construction that looks right and
 * separates nothing. */
int hi_lists_filter_half(const plat_addr_map_t *m, int half,
                         int cha, hi_list_filter_t *out);

/* Build the filter for a band of @k adjacent sets whose common high bits are
 * @band (the band's index, 0 .. nsets/k - 1).  @k must be a power of two in
 * [1, nsets].  k == nsets is the whole set space (mask 0).  Returns -1 on a
 * bad argument or an unverified set range. */
int hi_lists_filter_band(const plat_addr_map_t *m, uint32_t k, uint32_t band,
                         int cha, hi_list_filter_t *out);

/**
 * hi_lists_filter_band_half - a band of @k sets INSIDE one set half.
 *
 * The two constraints composed, which is what ldir_sf_busy v2's
 * `alloc.dev(victim)` arena needs (ds §3.1, §8.5): the pressure must stay in
 * set-half 1 -- that is what keeps a capacity victim from ever touching a line
 * the probe is about to read, and G1 is what proves it held -- and inside that
 * half it must be packed into K = 32 adjacent sets, so that 2048 lines land 64
 * to a set and every insert victimises.
 *
 * @k:    a power of two in [1, nsets/2].  It counts sets WITHIN the half.
 * @band: which band of @k, 0 .. nsets/(2k) - 1, indexed inside the half.
 *
 * hi_lists_filter_band() alone cannot express this: its band index runs over
 * the WHOLE set space, so half of its bands are in the wrong half and the
 * caller would have to know the encoding to pick a right one -- which is a
 * second place that knows where the set field sits.
 *
 * Returns -1 on a bad argument or an unverified set range.
 */
int hi_lists_filter_band_half(const plat_addr_map_t *m, uint32_t k,
                              uint32_t band, int half, int cha,
                              hi_list_filter_t *out);

/**
 * hi_lists_filter_band_half_bits - a band of @k sets inside one half that
 * varies ONLY over the set-index bits @allow permits.
 *
 * WHY THIS EXISTS.  hi_lists_filter_band_half() builds a band of @k ADJACENT
 * sets, so the bits it leaves free are always the lowest log2(k) of the set
 * index.  On this machine that is wrong for any family the DEVICE has to hold:
 * a host snoop-filter set is PA[16:6], but the device's DCOH bucket index is
 * PA[6] and PA[8..16] -- PA[7] is a KERNEL bit, so it does not move the bucket
 * (dcoh_geometry, geometry.json: bucket_bits / kernel_bits).  Two SF sets that
 * differ only in PA[7] are therefore ONE DCOH bucket, and a 32-set adjacent
 * band collapses into 16 buckets holding twice what was intended.  With W = 4
 * ways that turned ldir_sf_busy v2.1's 128-line arena into a family the device
 * could never hold -- it thrashed at t_thrash instead of hitting, and the
 * whole `victim` construction rested on a residency that did not exist
 * (doc/opened_issues/device_cached_not_tracked/README.md section 12).
 *
 * @allow: a mask in SET-INDEX space of the bits the band may vary over. The
 *         log2(k) LOWEST allowed bits below the half bit are left free; every
 *         other bit below the half bit is pinned, and the half bit is pinned to
 *         @half. @allow == 0 means "every bit", i.e. exactly
 *         hi_lists_filter_band_half().
 * @band:  which combination of the PINNED sub-half bits, 0 .. 2^p - 1 where p
 *         is how many of them there are. Deposited into those bit positions in
 *         order, so band 0 is always the lowest such band.
 *
 * The DCOH-safe value of @allow on this machine is HI_LISTS_ALLOW_DCOH.
 *
 * Returns -1 on a bad argument, an unverified set range, or when @allow does
 * not offer log2(k) usable bits below the half bit.
 */
int hi_lists_filter_band_half_bits(const plat_addr_map_t *m, uint32_t k,
                                   uint32_t band, int half, uint32_t allow,
                                   int cha, hi_list_filter_t *out);

/* Set-index bits that move the DEVICE's DCOH bucket, for @allow above.  The
 * set index starts at PA[6], so set-index bit i is PA[6+i]; the DCOH indexes
 * on PA[6] and PA[8..16], which is every set-index bit EXCEPT bit 1 (PA[7]).
 * Measured: log/dcoh_geometry/geom_20260825_161026/geometry.json bucket_bits.
 * A map whose set field does not start at PA[6] makes this constant wrong --
 * hi_lists_filter_band_half_bits() has no way to check that, so a new machine
 * needs the bucket bits re-measured before this is reused. */
#define HI_LISTS_ALLOW_DCOH 0x7fdu

/**
 * hi_lists_enum - every line of @chunks that lands in @f's bucket.
 *
 * @m:        the measured address map.  Needs a HIGH TABLE (c0 >= 0) whenever
 *            @chunks spans more than the map's own 1 GiB window -- without
 *            one, plat_addr_cha_of() refuses every PA outside that window and
 *            the list comes back short (and the count of refusals says so).
 * @out:      receives the line VAs, ascending within each chunk, chunks in
 *            the order given.  May be NULL to COUNT only.
 * @max:      capacity of @out; ignored when @out is NULL.
 * @skipped_unmapped: (may be NULL) lines the map refused to answer for.
 *
 * Returns the number of lines that MATCHED (which may exceed @max -- the
 * caller sees that and can grow its buffer), or -1 on a bad argument.  Only
 * min(returned, @max) entries are written.
 */
long hi_lists_enum(const plat_addr_map_t *m,
                   const hi_list_chunk_t *chunks, int nchunks,
                   const hi_list_filter_t *f,
                   volatile uint64_t **out, long max,
                   long *skipped_unmapped);

/**
 * hi_lists_set_hist_chunks - how the lines of a list spread over the band's
 * sets.
 *
 * @chunks/@nchunks: the SAME chunk list @lines was enumerated from.  A set
 *            index is a function of the physical address and the list carries
 *            virtual ones; the chunk list is the only pure translation between
 *            them.  A line that lies in none of the chunks is an error, not a
 *            skip -- it means the caller mixed two buffers' lists.
 * @lines/@n: the list, as hi_lists_enum() wrote it.
 * @f:        the band the list was built for.
 * @hist/@nhist: REQUIRED, indexed by the band-relative set number (the free
 *            set bits, packed down to bit 0).  For a band of K sets, @nhist
 *            must be at least K.
 * @maxcount: (may be NULL) receives the LARGEST per-set count.
 *
 * Returns the number of DISTINCT sets the list touches, or -1 on a bad
 * argument, a line outside every chunk, or a set index the map refuses.
 *
 * WHY THE MAX MATTERS MORE THAN THE MEAN.  ds §12's per-set budget is a cap on
 * live entries in ONE set; a list whose lines are evenly spread has a max
 * close to the mean, but a device walker family's first 2^k addresses are a
 * COSET and are not spread evenly at all (ds §8.5 step 4).  The gate is the
 * max, measured, never the mean assumed.
 */
long hi_lists_set_hist_chunks(const plat_addr_map_t *m,
                              const hi_list_chunk_t *chunks, int nchunks,
                              volatile uint64_t *const *lines, long n,
                              const hi_list_filter_t *f,
                              uint32_t *hist, long nhist, uint32_t *maxcount);

/**
 * hi_lists_sample_idx - which entries of an n-line list to re-hammer (G7).
 *
 * ds §3.1 step 3: at least @min_n lines, or 1 % of the list, whichever is
 * larger, drawn WITHOUT replacement and spread over the whole list.  Returns
 * the number of indices written to @out (<= @max), or -1 on a bad argument.
 *
 * Deterministic in @seed, so a run's purity check is reproducible from its
 * manifest.  PURE.
 */
long hi_lists_sample_idx(long n, long min_n, uint64_t seed,
                         long *out, long max);

/* ds §12's three hard constraints, as ONE predicate over the numbers a run
 * resolved.  Every field is a count the runner already knows before it
 * allocates anything, which is the point: the check has to happen at
 * parse/calibration time and REFUSE, not degrade silently at run time. */
typedef struct {
    uint32_t k_sets;        /* the band's set count; 0 or nsets = no band   */
    long     ring_lines;    /* the probe ring                               */
    long     arena_lines;   /* the pressure arena                           */
    int      holder_cores;  /* cores holding the ring's lines               */
    int      press_cores;   /* cores holding the arena's lines              */
    int      sf_set_budget; /* 0 -> HI_LISTS_SF_SET_BUDGET                  */
    int      l2_set_cap;    /* 0 -> HOLD_POOL_L2_SET_CAP (12)               */
    int      press_bounded; /* 1 = the pressure releases each line it takes
                             * (flush / CleanEvict), so its live footprint is
                             * a few in-flight lines rather than the arena   */
} hi_lists_budget_t;

/* 0 = the band fits; -1 = it does not, and @why (may be NULL) receives a
 * one-line reason naming the constraint and both numbers. */
int hi_lists_budget_check(const hi_lists_budget_t *b, char *why, size_t nwhy);

#endif /* COHERENCE_HI_LISTS_H */
