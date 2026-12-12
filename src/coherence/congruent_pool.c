/**
 * File: src/coherence/congruent_pool.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: see include/coherence/congruent_pool.h.
 *   Design spec: doc/specs/done/2026-08-22-rsf-congruent-geometry-ds.zh.md section 3.5.
 */

#include <stdio.h>
#include <string.h>

#include "coherence/congruent_pool.h"

#define CP_LINE 64u

static const char *CP_NAME[CP_NCLASS] = {
    "U", "C", "S", "CS", "nC", "nC_S", "CS_flip"
};

int cp_class_parse(const char *name, cp_class_t *cls, int *flip_bit)
{
    if (!name || !cls || !flip_bit) return -1;
    *flip_bit = -1;
    for (int i = 0; i < CP_NCLASS; i++) {
        if (i == (int)CP_CS_FLIP) continue;           /* needs the bit suffix */
        if (!strcmp(name, CP_NAME[i])) { *cls = (cp_class_t)i; return 0; }
    }
    int b = -1;
    if (sscanf(name, "CS_flip%d", &b) == 1 && b >= 0 && b < 64) {
        *cls = CP_CS_FLIP; *flip_bit = b; return 0;
    }
    return -1;
}

const char *cp_class_name(cp_class_t cls, int flip_bit, char *buf, size_t n)
{
    if (!buf || n == 0) return "?";
    if (cls < 0 || cls >= CP_NCLASS) { snprintf(buf, n, "?"); return buf; }
    if (cls == CP_CS_FLIP) snprintf(buf, n, "CS_flip%d", flip_bit);
    else                   snprintf(buf, n, "%s", CP_NAME[cls]);
    return buf;
}

uint64_t cp_line_pa(const plat_buf_t *buf, uint64_t line_idx)
{
    if (!buf || !buf->chunks) return 0;
    uint64_t seen = 0;
    for (size_t c = 0; c < buf->nchunks; c++) {
        uint64_t nl = (uint64_t)(buf->chunks[c].bytes / CP_LINE);
        if (line_idx < seen + nl)
            return buf->chunks[c].phys + (line_idx - seen) * CP_LINE;
        seen += nl;
    }
    return 0;
}

/* The one predicate. Everything above it is bookkeeping.
 *
 * CP_CS_FLIP has two halves because "is bit b in the RSF's set index?" is a
 * different question above and below the LOCAL SF's verified set range:
 *   - b inside [set_lo, set_hi]: same slice, set index differing in exactly
 *     that one bit. If the RSF indexes on the same bits, such a line lands in
 *     a DIFFERENT RSF set and applies no pressure; if it does not, the line is
 *     as congruent as any CS line. The class is therefore DISJOINT from CS.
 *   - b above set_hi: same slice, same set, and PA bit b opposite. If the RSF
 *     index also uses bit b, these lines miss the victim's set. The class is a
 *     SUBSET of CS. */
static int cp_match(cp_class_t cls, int flip_bit,
                    int cha, uint32_t set, uint64_t pa,
                    int vcha, uint32_t vset, uint64_t vpa,
                    int set_lo, int set_hi)
{
    switch (cls) {
    case CP_U:      return 1;
    case CP_C:      return cha == vcha;
    case CP_S:      return set == vset;
    case CP_CS:     return cha == vcha && set == vset;
    case CP_NC:     return cha != vcha;
    case CP_NC_S:   return cha != vcha && set == vset;
    case CP_CS_FLIP:
        if (cha != vcha) return 0;
        if (flip_bit >= set_lo && flip_bit <= set_hi)
            return (set ^ vset) == (1u << (flip_bit - set_lo));
        if (flip_bit > set_hi && flip_bit < 64)
            return set == vset && (((pa ^ vpa) >> flip_bit) & 1ULL) != 0;
        return 0;                                  /* below the set range: no */
    default:        return 0;
    }
}

long congruent_pool_enum(const plat_addr_map_t *m, const plat_buf_t *buf,
                         uint64_t victim_pa, cp_class_t cls, int flip_bit,
                         uint32_t *out, long max, long *skipped_unmapped)
{
    if (skipped_unmapped) *skipped_unmapped = 0;
    if (!m || !buf || !out || max <= 0) return -1;
    if (!buf->chunks || buf->nchunks == 0) return -1;
    /* Without a fitted high table the map answers inside ONE 1 GiB window
     * only, and a multi-page pool would silently lose every line outside it.
     * Refuse rather than enumerate a fraction of the buffer. */
    if (m->c0 < 0) return -1;
    if (m->set_lo <= 0 || m->set_hi < m->set_lo) return -1;
    if (cls < 0 || cls >= CP_NCLASS) return -1;
    if (cls == CP_CS_FLIP && (flip_bit < m->set_lo || flip_bit >= 64)) return -1;

    int      vcha = plat_addr_cha_of(m, victim_pa);
    uint32_t vset = plat_addr_set_of(m, victim_pa);
    if (vcha < 0 || vset == 0xFFFFFFFFu) return -1;

    long n = 0, skipped = 0;
    uint64_t line = 0;
    for (size_t c = 0; c < buf->nchunks && n < max; c++) {
        uint64_t nl = (uint64_t)(buf->chunks[c].bytes / CP_LINE);
        uint64_t p0 = buf->chunks[c].phys;
        for (uint64_t k = 0; k < nl; k++, line++) {
            uint64_t pa = p0 + k * CP_LINE;
            if (pa == victim_pa) continue;         /* never attack with itself */
            int cha = plat_addr_cha_of(m, pa);
            if (cha < 0) { skipped++; continue; }
            uint32_t set = plat_addr_set_of(m, pa);
            if (set == 0xFFFFFFFFu) { skipped++; continue; }
            if (!cp_match(cls, flip_bit, cha, set, pa, vcha, vset, victim_pa,
                          m->set_lo, m->set_hi)) continue;
            out[n++] = (uint32_t)line;
            if (n >= max) break;
        }
    }
    if (skipped_unmapped) *skipped_unmapped = skipped;
    return n;
}

void congruent_pool_shuffle(uint32_t *ids, long n, uint64_t seed)
{
    if (!ids || n <= 1) return;
    uint64_t s = seed;
    for (long i = n - 1; i > 0; i--) {
        uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z ^= z >> 31;
        long j = (long)(z % (uint64_t)(i + 1));
        uint32_t t = ids[i]; ids[i] = ids[j]; ids[j] = t;
    }
}
