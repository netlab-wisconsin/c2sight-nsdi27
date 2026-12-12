/* tl_addr.c — the simulator's address maps (ds s3.2 / s3.2.1).
 *
 * A trace carries LOGICAL addresses.  Nothing downstream may treat one as a
 * physical address, so this module owns the single place where a logical
 * address becomes a sim PA, and the three maps that read that sim PA:
 *
 *   page map   TL_PMAP_IDENTITY  sim_pa = logical                (assumed)
 *              TL_PMAP_HASH      first touch of a page picks a frame from
 *                                splitmix64(page ^ seed), linear-probed in a
 *                                frame bitmap so no two pages ever alias
 *   cha_map    TL_CHA_MOD        (sim_pa >> 6) % n_cha           (assumed)
 *              TL_CHA_HASHMOD    splitmix64((sim_pa >> 6) ^ seed) % n_cha
 *              TL_CHA_MEASURED   plat_addr_cha_of() — -1 outside its verified
 *                                range, never a guess (ds s3.2.1)
 *   sf_set_map (sim_pa >> 6) % sf_sets                            (assumed)
 *   imc_map    (sim_pa / imc_interleave_bytes) % n_imc            (assumed)
 *
 * Everything is deterministic in (seed, touch order): no rand, no clock. */
#include <stdlib.h>
#include <string.h>
#include "tl_addr.h"

/* Largest frame-index width we will build a bitmap for: 2^32 frames = 512 MiB
 * of bitmap.  A real run uses pa_bits 36 with 4 KiB pages -> 2 MiB. */
#define TL_FRAME_SHIFT_MAX 32
#define TL_PT_EMPTY        UINT64_MAX
#define TL_PT_CAP_INIT     1024u

uint64_t tl_splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static int is_pow2(uint64_t v) { return v != 0 && (v & (v - 1)) == 0; }

/* Total: 64 for 0, so a map whose page_bytes was never validated cannot spin
 * this function forever. */
static int ctz64(uint64_t v)
{
    if (v == 0) return 64;
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctzll(v);
#else
    int n = 0;
    while ((v & 1ULL) == 0) { v >>= 1; n++; }
    return n;
#endif
}

/* ---- the first-touch page table (open addressing, load factor 1/2) ------- */

static size_t pt_slot(const uint64_t *key, size_t cap, uint64_t page)
{
    size_t mask = cap - 1;
    size_t i = (size_t)(tl_splitmix64(page) & (uint64_t)mask);
    while (key[i] != TL_PT_EMPTY && key[i] != page) i = (i + 1) & mask;
    return i;
}

static int pt_alloc(tl_addr_map_t *m, size_t cap)
{
    uint64_t *k = malloc(cap * sizeof *k);
    uint64_t *v = malloc(cap * sizeof *v);
    if (!k || !v) { free(k); free(v); return -1; }
    for (size_t i = 0; i < cap; i++) k[i] = TL_PT_EMPTY;
    memset(v, 0, cap * sizeof *v);
    m->pt_key = k; m->pt_val = v; m->pt_cap = cap; m->pt_n = 0;
    return 0;
}

static int pt_grow(tl_addr_map_t *m)
{
    size_t ncap = m->pt_cap * 2;
    uint64_t *nk = malloc(ncap * sizeof *nk);
    uint64_t *nv = malloc(ncap * sizeof *nv);
    if (!nk || !nv) { free(nk); free(nv); return -1; }
    for (size_t i = 0; i < ncap; i++) nk[i] = TL_PT_EMPTY;
    memset(nv, 0, ncap * sizeof *nv);
    for (size_t i = 0; i < m->pt_cap; i++) {
        if (m->pt_key[i] == TL_PT_EMPTY) continue;
        size_t j = pt_slot(nk, ncap, m->pt_key[i]);
        nk[j] = m->pt_key[i];
        nv[j] = m->pt_val[i];
    }
    free(m->pt_key); free(m->pt_val);
    m->pt_key = nk; m->pt_val = nv; m->pt_cap = ncap;
    return 0;
}

/* ---- frame allocation ---------------------------------------------------- */

static int frame_taken(const tl_addr_map_t *m, uint64_t f)
{
    return (m->frame_used[f >> 3] >> (f & 7)) & 1u;
}

static void frame_take(tl_addr_map_t *m, uint64_t f)
{
    m->frame_used[f >> 3] |= (uint8_t)(1u << (f & 7));
}

/* splitmix64(page ^ seed), then linear probe. UINT64_MAX when frames run out. */
static uint64_t frame_alloc(tl_addr_map_t *m, uint64_t page)
{
    if (m->pages_touched >= m->n_frames) return UINT64_MAX;
    uint64_t mask = m->n_frames - 1;
    uint64_t f = tl_splitmix64(page ^ m->seed) & mask;
    for (uint64_t k = 0; k < m->n_frames; k++) {
        uint64_t c = (f + k) & mask;
        if (!frame_taken(m, c)) { frame_take(m, c); return c; }
    }
    return UINT64_MAX;
}

/* ---- public -------------------------------------------------------------- */

int tl_addr_init(tl_addr_map_t *m, tl_pmap_mode_t pmap, uint64_t page_bytes, uint64_t seed, int pa_bits,
                 const int n_cha[TL_SOCK_N], const int n_imc[TL_SOCK_N], tl_cha_mode_t cha_mode,
                 uint32_t sf_sets, uint32_t imc_interleave_bytes)
{
    if (!m || !n_cha || !n_imc) return -1;
    if (!is_pow2(page_bytes) || page_bytes < TL_LINE_BYTES) return -1;
    if (sf_sets == 0 || imc_interleave_bytes == 0) return -1;
    if (pmap != TL_PMAP_IDENTITY && pmap != TL_PMAP_HASH) return -1;
    if (cha_mode != TL_CHA_MOD && cha_mode != TL_CHA_HASHMOD && cha_mode != TL_CHA_MEASURED) return -1;

    int page_shift = ctz64(page_bytes);
    if (pa_bits <= page_shift || pa_bits > 63) return -1;
    int frame_shift = pa_bits - page_shift;
    /* The cap is the frame BITMAP's, so it binds TL_PMAP_HASH only: identity
     * allocates no bitmap and must accept a full-width pa_bits (a 4 KiB / 46-bit
     * host PA is an ordinary profile). */
    if (pmap == TL_PMAP_HASH && frame_shift > TL_FRAME_SHIFT_MAX) return -1;

    memset(m, 0, sizeof *m);
    m->pmap_mode = pmap;
    m->page_bytes = page_bytes;
    m->seed = seed;
    m->pa_bits = pa_bits;
    m->cha_mode = cha_mode;
    m->sf_sets = sf_sets;
    m->imc_interleave_bytes = imc_interleave_bytes;
    m->n_frames = 1ULL << frame_shift;
    for (int s = 0; s < TL_SOCK_N; s++) {
        if (n_cha[s] <= 0 || n_imc[s] <= 0) return -1;
        m->n_cha[s] = n_cha[s];
        m->n_imc[s] = n_imc[s];
        m->measured[s] = NULL;
    }
    if (pt_alloc(m, TL_PT_CAP_INIT) != 0) return -1;
    if (pmap == TL_PMAP_HASH) {
        /* one bit per frame; frame_shift <= 32 keeps this <= 512 MiB */
        size_t bytes = (size_t)(m->n_frames >> 3);
        if (bytes == 0) bytes = 1;
        m->frame_used = calloc(bytes, 1);
        if (!m->frame_used) { tl_addr_free(m); return -1; }
    }
    return 0;
}

void tl_addr_free(tl_addr_map_t *m)
{
    if (!m) return;
    free(m->pt_key);   m->pt_key = NULL;
    free(m->pt_val);   m->pt_val = NULL;
    free(m->frame_used); m->frame_used = NULL;
    m->pt_cap = 0; m->pt_n = 0;
}

uint64_t tl_addr_sim_pa(tl_addr_map_t *m, uint64_t logical)
{
    if (!m || !m->pt_key) return UINT64_MAX;
    int page_shift = ctz64(m->page_bytes);
    uint64_t page   = logical >> page_shift;
    uint64_t offset = logical & (m->page_bytes - 1);
    if (page == TL_PT_EMPTY) return UINT64_MAX;      /* the empty-slot sentinel */

    size_t i = pt_slot(m->pt_key, m->pt_cap, page);
    if (m->pt_key[i] == page) return (m->pt_val[i] << page_shift) | offset;

    /* First touch.  Grow BEFORE inserting, so the load factor stays <= 1/2 and
     * pt_slot's probe always meets an empty slot; growing after the insert let
     * a failed realloc march the table to 100 % and spin pt_slot forever.  A
     * failed grow leaves the map exactly as it was -- no key, no frame -- so
     * the UINT64_MAX the caller sees is the truth about the map's state. */
    if ((m->pt_n + 1) * 2 > m->pt_cap) {
        if (pt_grow(m) != 0) return UINT64_MAX;
        i = pt_slot(m->pt_key, m->pt_cap, page);   /* the old index is stale */
    }
    uint64_t frame;
    if (m->pmap_mode == TL_PMAP_IDENTITY) {
        frame = page;
    } else {
        frame = frame_alloc(m, page);
        if (frame == UINT64_MAX) return UINT64_MAX;
    }
    m->pt_key[i] = page;
    m->pt_val[i] = frame;
    m->pt_n++;
    m->pages_touched++;
    return (frame << page_shift) | offset;
}

int tl_addr_cha(const tl_addr_map_t *m, tl_sock_t home, uint64_t sim_pa)
{
    if (!m || (unsigned)home >= (unsigned)TL_SOCK_N) return -1;
    if (m->n_cha[home] <= 0) return -1;            /* never a divide by zero */
    uint64_t n = (uint64_t)m->n_cha[home];
    switch (m->cha_mode) {
    case TL_CHA_MOD:
        return (int)((sim_pa >> 6) % n);
    case TL_CHA_HASHMOD:
        return (int)(tl_splitmix64((sim_pa >> 6) ^ m->seed) % n);
    case TL_CHA_MEASURED: {
        if (!m->measured[home]) return -1;
        int c = plat_addr_cha_of(m->measured[home], sim_pa);
        /* -1 (outside the verified range) passes straight through; an id the
         * topology cannot hold is equally unusable, so it becomes -1 too. */
        return (c < 0 || (uint64_t)c >= n) ? -1 : c;
    }
    default:
        return -1;
    }
}

uint32_t tl_addr_sf_set(const tl_addr_map_t *m, uint64_t sim_pa)
{
    /* UINT32_MAX, not 0: ds s3.2.1 warns that "set index unverified" must
     * never be read as "everything lands in set 0", and plat_addr_set_of()
     * uses the same sentinel. */
    if (!m || m->sf_sets == 0) return UINT32_MAX;
    return (uint32_t)((sim_pa >> 6) % m->sf_sets);
}

int tl_addr_imc(const tl_addr_map_t *m, tl_sock_t home, uint64_t sim_pa)
{
    if (!m || (unsigned)home >= (unsigned)TL_SOCK_N) return -1;
    if (m->n_imc[home] <= 0 || m->imc_interleave_bytes == 0) return -1;
    return (int)((sim_pa / m->imc_interleave_bytes) % (uint64_t)m->n_imc[home]);
}
