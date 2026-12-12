/**
 * File: src/experiments/cha_imc_bottleneck/gd_map.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The seed-relative PA -> imc_box model of ds §3.1. gd_map.h owns the
 *   contract and the reason a seed exists at all; this file is only the
 *   arithmetic, the CLI spelling, and the shadow-line chooser.
 *
 *   PURE: no hardware, no I/O, no allocation, no libc beyond string/ctype
 *   formatting. tests/unit/gd_map_test.c drives it directly, and
 *   `make check` must stay green without root and without the FPGA.
 *
 *   THREE DECISIONS THIS FILE MAKES, AND THE BUG EACH ONE PREVENTS:
 *
 *   1. A REPEATED BIT IN ONE TERM FIELD IS REFUSED. In GF(2) the term
 *      PA[8]^PA[8] cancels to the constant 0; in the mask representation used
 *      here `mask |= 1<<8` twice is idempotent and yields PA[8]. The two
 *      readings disagree, so "8,8" has no defensible meaning and
 *      gd_map_parse_terms() rejects it instead of silently picking one.
 *
 *   2. A seed_box THAT DOES NOT FIT GD_MAP_BOXBITS IS REFUSED. gd_map_box_of()
 *      only ever composes bits 0..GD_MAP_BOXBITS-1, so a seed_box of 8 would
 *      have its bit 3 dropped and every prediction would come back as box 0
 *      while looking perfectly well formed. That is exactly the silent-poison
 *      class the odd-box refusal in the header is guarding against, so it is
 *      refused the same way. This rig's populated boxes are 0/2/4/6
 *      (doc/opened_issues/imc_pa_mapping/README.md), all within range.
 *
 *   3. gd_map_shadow_pick() USES THE COMPILED-IN ds TERM SET, not a caller
 *      term set -- it takes no gd_map_t (see the header's prototype). That is
 *      sound only because plan §7 makes the compiled-in constants and the
 *      --imc-model file agree or fail G_IMC_MODEL and stop the run: the two
 *      term sets are identical by the time any window is classified. If that
 *      gate is ever relaxed, this function must grow a gd_map_t argument.
 */

#include "gd_map.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Enumeration granularity of a shadow candidate. NOT a controller stride:
 * ds §3.1 is explicit that PA[7:6] take no part in the measured model, so 64 B
 * is only how lines are counted, never a reason to expect the next line on
 * another box. */
#define GD_MAP_LINE 64ull

/* How many pseudo-random draws a candidate search makes before it falls back
 * to a deterministic sweep of the whole window. The sweep is what makes the
 * "may be < want" in the header a statement about the window being full,
 * rather than about an unlucky seed. */
#define GD_MAP_PICK_TRIES 256ull

/* --------------------------------------------------------------------------
 * splitmix64 -- Steele/Lea/Flood, "Fast Splittable Pseudorandom Number
 * Generators" (OOPSLA'14); the constants are that paper's. Written out here
 * on purpose: this translation unit must stay dependency-free so tests/unit
 * can link it alone, and the stream must be reproducible from the manifest
 * seed on any host, so it may not become "whatever the platform RNG does".
 * ------------------------------------------------------------------------ */
static uint64_t gd_splitmix64(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

void gd_map_init_ds(gd_map_t *m)
{
    if (!m) return;
    m->term[0] = GD_MAP_TERM_B0;
    m->term[1] = GD_MAP_TERM_B1;
    m->term[2] = GD_MAP_TERM_B2;
    m->seed_pa = 0;
    m->seed_box = -1;
}

/* --------------------------------------------------------------------------
 * Term-set spelling
 * ------------------------------------------------------------------------ */

/* Parse one '|'-delimited field [s, e) into @mask. An empty field is a legal
 * empty mask (header: "this box bit is constant in a window"). Everything else
 * is strict on purpose -- a term set that came out of a manifest and parses
 * "nearly right" would relabel every PA in the pool. */
static int gd_parse_field(const char *s, const char *e, uint64_t *mask)
{
    uint64_t m = 0;

    if (s == e) { *mask = 0; return 0; }        /* empty field, empty mask */

    for (const char *p = s;;) {
        /* isdigit() first, so strtol's leading-whitespace skip and its
         * accepted '+'/'-' sign cannot smuggle in " 8" or "+8" or "-8". */
        if (p >= e || !isdigit((unsigned char)*p)) return -1;

        char *ep = NULL;
        long v = strtol(p, &ep, 10);
        if (ep == p) return -1;                 /* no digits consumed */
        if (v < 0 || v > 63) return -1;         /* PA bit index range */
        if (m & (1ull << v)) return -1;         /* repeated bit, see header */
        m |= 1ull << v;

        p = ep;                                 /* digits cannot cross ',' or '|' */
        if (p == e) break;
        if (*p != ',') return -1;               /* trailing garbage in the field */
        p++;
    }

    *mask = m;
    return 0;
}

int gd_map_parse_terms(const char *spec, gd_map_t *out)
{
    if (!spec || !out) return -1;

    /* Parse into a local and publish only on success: the header promises
     * *out is untouched on error, and a half-applied term set is worse than
     * no term set at all. */
    gd_map_t tmp;
    gd_map_init_ds(&tmp);
    tmp.term[0] = 0;                            /* bit 0 is never spelled */

    const char *p = spec;
    for (int k = 1; k < GD_MAP_BOXBITS; k++) {
        int last = (k == GD_MAP_BOXBITS - 1);
        const char *e = strchr(p, '|');

        if (last) {
            /* A field past the last one is REFUSED, not ignored: a machine
             * that needs a term set for box bit 0 is a different interleave
             * and needs a schema bump (gd_map.h). */
            if (e) return -1;
            e = p + strlen(p);
        } else if (!e) {
            return -1;                          /* one field too few */
        }

        if (gd_parse_field(p, e, &tmp.term[k]) != 0) return -1;
        if (!last) p = e + 1;
    }

    *out = tmp;
    return 0;
}

/* Append @s to @buf, never past @n-1 bytes plus the NUL. Once the buffer is
 * full every further call is a no-op, so a short manifest buffer truncates the
 * string instead of corrupting the stack. */
static void gd_str_put(char *buf, size_t n, size_t *used, const char *s)
{
    if (*used + 1 >= n) return;
    size_t room = n - *used - 1;
    size_t len = strlen(s);
    if (len > room) len = room;
    memcpy(buf + *used, s, len);
    *used += len;
    buf[*used] = '\0';
}

char *gd_map_terms_str(const gd_map_t *m, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    buf[0] = '\0';
    if (!m) return buf;

    size_t used = 0;
    for (int k = 1; k < GD_MAP_BOXBITS; k++) {
        if (k > 1) gd_str_put(buf, n, &used, "|");   /* an empty field still gets its '|' */

        uint64_t mask = m->term[k];
        int first = 1;
        while (mask) {                               /* ctz walk == ascending bit order */
            int b = __builtin_ctzll(mask);
            mask &= mask - 1;

            char num[16];
            snprintf(num, sizeof(num), "%d", b);
            gd_str_put(buf, n, &used, first ? "" : ",");
            gd_str_put(buf, n, &used, num);
            first = 0;
        }
    }
    return buf;
}

int gd_map_terms_equal(const gd_map_t *a, const gd_map_t *b)
{
    if (!a || !b) return 0;
    for (int k = 0; k < GD_MAP_BOXBITS; k++)
        if (a->term[k] != b->term[k]) return 0;
    return 1;
}

uint64_t gd_map_terms_id(const gd_map_t *m)
{
    if (!m) return 0;

    /* FNV-1a 64 (Fowler/Noll/Vo), offset basis and prime as published. The
     * masks are fed BYTE BY BYTE in little-endian order rather than as
     * uint64_t words, so the id is a property of the term set and not of the
     * host that computed it -- the CSV's imc_model_id has to mean the same
     * thing in a reducer running anywhere. */
    uint64_t h = 0xcbf29ce484222325ull;
    for (int k = 0; k < GD_MAP_BOXBITS; k++) {
        uint64_t v = m->term[k];
        for (int i = 0; i < 8; i++) {
            h ^= (v >> (8 * i)) & 0xffull;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}

/* --------------------------------------------------------------------------
 * Seed and classification
 * ------------------------------------------------------------------------ */

int gd_map_set_seed(gd_map_t *m, uint64_t seed_pa, int seed_box)
{
    if (!m) return -1;
    if (seed_box < 0) return -1;
    if (seed_box >= (1 << GD_MAP_BOXBITS)) return -1;   /* decision 2 in the file header */

    /* An odd box index with no term set for bit 0 is unreachable by
     * gd_map_box_of(): bit 0 would be pinned at 1 for every PA in the window,
     * i.e. the whole window would be labelled with a box this rig does not
     * populate. That is a measurement error upstream (the classifier hammered
     * an unpopulated box), so refuse rather than anchor on it. */
    if ((seed_box & 1) && m->term[0] == 0) return -1;

    m->seed_pa = seed_pa;
    m->seed_box = seed_box;
    return 0;
}

int gd_map_box_of(const gd_map_t *m, uint64_t pa)
{
    if (!m || m->seed_box < 0) return -1;

    uint64_t d = pa ^ m->seed_pa;
    int box = 0;
    for (int k = 0; k < GD_MAP_BOXBITS; k++) {
        int bit = ((m->seed_box >> k) & 1) ^ gd_map_parity(d, m->term[k]);
        box |= bit << k;
    }
    return box;
}

/* --------------------------------------------------------------------------
 * Shadow lines
 * ------------------------------------------------------------------------ */

static int gd_used(const uint64_t *out, long n, uint64_t pa)
{
    for (long i = 0; i < n; i++)
        if (out[i] == pa) return 1;
    return 0;
}

/* The @t-th candidate line offset inside the window: GD_MAP_PICK_TRIES
 * pseudo-random draws, then a deterministic sweep of every line. The sweep is
 * why a search can only fail when the window genuinely has no unused line
 * left, which is the one case the header lets us return short on. */
static uint64_t gd_cand_off(uint64_t t, uint64_t bytes, uint64_t *st)
{
    if (t < GD_MAP_PICK_TRIES)
        return gd_splitmix64(st) & (bytes - 1) & ~(GD_MAP_LINE - 1);
    return ((t - GD_MAP_PICK_TRIES) * GD_MAP_LINE) & (bytes - 1);
}

long gd_map_shadow_pick(uint64_t base, uint64_t bytes, uint64_t seed_pa,
                        long want, uint64_t rseed, uint64_t *out)
{
    if (!out || want <= 0) return -1;
    if (bytes < 4096 || (bytes & (bytes - 1)) != 0) return -1;
    /* A window base that is not line-aligned would hand the pool PAs that are
     * not line addresses; every one of them would then be classified for a
     * line it only partly covers. */
    if ((base & (GD_MAP_LINE - 1)) != 0) return -1;

    /* ds §3.1's term set, compiled in -- see decision 3 in the file header. */
    static const uint64_t term[GD_MAP_BOXBITS] = {
        GD_MAP_TERM_B0, GD_MAP_TERM_B1, GD_MAP_TERM_B2
    };

    const uint64_t nlines = bytes / GD_MAP_LINE;
    const uint64_t budget = GD_MAP_PICK_TRIES + nlines;
    uint64_t st = rseed;
    long n = 0;

    /* Coverage first (ds §3.1): for every term set with a bit that is FREE
     * inside this window -- bit b >= 6 so it is not inside a line, and
     * 1<<b < bytes so it actually moves within the window -- emit one line
     * whose term parity DIFFERS from the seed's and one whose term parity
     * MATCHES it. Without both, a window can be "verified" against a model
     * that was never asked to flip that bit. */
    for (int k = 0; k < GD_MAP_BOXBITS && n < want; k++) {
        uint64_t freeb = term[k] & ~(GD_MAP_LINE - 1) & (bytes - 1);
        if (!freeb) continue;                       /* nothing of term k moves here */
        uint64_t flip = freeb & (~freeb + 1);       /* lowest free bit of the term */

        for (uint64_t t = 0; t < budget; t++) {
            uint64_t off = gd_cand_off(t, bytes, &st);
            uint64_t pa1 = base + off;
            uint64_t pa2 = base + (off ^ flip);     /* still < bytes: flip < bytes */

            if (pa1 == seed_pa || pa2 == seed_pa) continue;
            if (gd_used(out, n, pa1) || gd_used(out, n, pa2)) continue;

            /* Parity is recomputed on the finished PAs rather than assumed
             * from `flip`. A window base that is line-aligned but not
             * bytes-aligned lets `base + off` carry past bit b, and then the
             * pair would NOT straddle the term. Checking beats assuming. */
            int p1 = gd_map_parity(pa1 ^ seed_pa, term[k]);
            int p2 = gd_map_parity(pa2 ^ seed_pa, term[k]);
            if (p1 == p2) continue;

            out[n++] = p1 ? pa1 : pa2;              /* parity differs from the seed */
            if (n < want) out[n++] = p1 ? pa2 : pa1;/* parity equals the seed */
            break;
        }
    }

    /* Then fill the rest across the window, so the verification set is not
     * only the handful of lines the model was built to like. */
    while (n < want) {
        int placed = 0;
        for (uint64_t t = 0; t < budget && !placed; t++) {
            uint64_t pa = base + gd_cand_off(t, bytes, &st);
            if (pa == seed_pa || gd_used(out, n, pa)) continue;
            out[n++] = pa;
            placed = 1;
        }
        if (!placed) break;                         /* window exhausted */
    }

    return n;
}
