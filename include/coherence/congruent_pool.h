/**
 * File: include/coherence/congruent_pool.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Pick the lines of a buffer that stand in a given ADDRESS RELATION to one
 *   victim line: same CHA slice, same set index, both, neither.
 *
 *   Design spec: doc/specs/done/2026-08-22-rsf-congruent-geometry-ds.zh.md section 3.5.
 *
 *   WHY THIS EXISTS. The Remote SF's replacement is probabilistic
 *   (doc/closed_issues/rsf_apparent_ways_revisit.md), so no eviction-set
 *   shrink can ever recover its associativity: `p = 1 - e^(-K/N)` depends
 *   only on the PRODUCT sets x ways. The only remaining handle is to change
 *   the DENOMINATOR -- feed the structure K lines that are all congruent with
 *   the victim and see whether its effective capacity collapses from N to w.
 *   That needs an enumerator that can say, for an arbitrary PA, which slice
 *   and which set it lands in. plat_addr_map_t is that table; this file is
 *   the predicate over it.
 *
 *   PURE. Nothing here touches hardware, opens a counter, or dereferences
 *   the buffer's memory: it reads chunks[].phys / chunks[].bytes and calls
 *   plat_addr_cha_of() / plat_addr_set_of(). That is what makes it unit
 *   testable with a synthetic map and a synthetic chunk list, which is the
 *   only gate that can catch "a plausible pool for the wrong set".
 *
 *   NO EXTRAPOLATION, INHERITED. plat_addr_cha_of() returns -1 for any PA
 *   whose bits the map never identified. Such a line is SKIPPED and counted,
 *   never guessed at -- a guessed slice would put a foreign line into a
 *   congruent pool and quietly weaken the very effect being measured.
 */

#ifndef __CONGRUENT_POOL_H__
#define __CONGRUENT_POOL_H__

#include <stdint.h>

#include "platform/plat_addr_map.h"
#include "platform/plat_mem.h"

/* The congruence classes of the design spec section 2. `flip_bit` is used by
 * CP_CS_FLIP only; every other class ignores it. */
typedef enum {
    CP_U = 0,      /* unconstrained: any line                                 */
    CP_C,          /* same CHA, any set                                       */
    CP_S,          /* same set, any CHA                                       */
    CP_CS,         /* same CHA AND same set (congruent)                       */
    CP_NC,         /* different CHA, any set                                   */
    CP_NC_S,       /* different CHA, same set                                  */
    CP_CS_FLIP,    /* same CHA, set index differing in exactly bit `flip_bit`
                    * (when flip_bit is inside [set_lo, set_hi]); above the
                    * set range: same CHA, same set, and PA bit `flip_bit`
                    * opposite to the victim's                                */
    CP_NCLASS
} cp_class_t;

/* "U" / "C" / "S" / "CS" / "nC" / "nC_S" / "CS_flip<b>" -> class + flip bit.
 * Returns 0 on success, -1 on an unknown name. @flip_bit is set to -1 for
 * every class but CP_CS_FLIP. */
int cp_class_parse(const char *name, cp_class_t *cls, int *flip_bit);

/* The canonical name of @cls. For CP_CS_FLIP pass the bit; the returned
 * pointer is a caller-supplied buffer @buf of at least 16 bytes so the
 * function stays reentrant. */
const char *cp_class_name(cp_class_t cls, int flip_bit, char *buf, size_t n);

/* The physical address of line @line_idx of @buf, counting lines in VIRTUAL
 * order across the chunk list (chunk 0's lines first). Returns 0 when the
 * index is past the end. PURE. */
uint64_t cp_line_pa(const plat_buf_t *buf, uint64_t line_idx);

/* Select every 64 B line of @buf that stands in relation @cls to @victim_pa,
 * writing the LINE INDEX (virtual order, the same index cp_line_pa takes)
 * into @out in ascending PA-chunk order.
 *
 * Returns the number of indices written, capped at @max, or -1 when the map
 * cannot answer at all: no high table (c0 < 0), an unverified set range, or a
 * victim PA the map refuses. @skipped_unmapped (may be NULL) receives the
 * number of lines the map refused -- a nonzero count on a run that expected
 * full coverage is a gate failure, not a rounding error.
 *
 * PURE: reads only @buf's chunk descriptors. */
long congruent_pool_enum(const plat_addr_map_t *m, const plat_buf_t *buf,
                         uint64_t victim_pa, cp_class_t cls, int flip_bit,
                         uint32_t *out, long max, long *skipped_unmapped);

/* In-place Fisher-Yates over @ids with a splitmix64 stream seeded by @seed.
 * CP_U and CP_NC MUST be shuffled before a ladder takes "the first K": their
 * PA-ascending prefix is a physically contiguous run, which is the previous
 * campaign's stride-1 fill wearing a new name. PURE. */
void congruent_pool_shuffle(uint32_t *ids, long n, uint64_t seed);

#endif /* __CONGRUENT_POOL_H__ */
