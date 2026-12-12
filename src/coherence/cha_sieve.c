/**
 * File: src/coherence/cha_sieve.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of the CHA sieve. Contract, vocabulary and rationale live
 *   in include/coherence/cha_sieve.h and in the design spec it names.
 */

#include "coherence/cha_sieve.h"

#include <immintrin.h>
#include <stdio.h>

#include "coherence/line_state.h"   /* ls_settle_us: the one post-op drain spin */
#include "platform/plat_cpu.h"
#include "platform/plat_timer.h"

#define LINE_BYTES 64ULL

/* The CHA counters are architecturally 48-bit and this part returns garbage
 * above bit 47 (see plat_pmon_cha.h). plat_cha_snap_slot hands back RAW
 * read-backs, so the mask+clamp that plat_cha_delta() applies has to be
 * applied here too -- one glitched read would otherwise win every argmax. */
#define MASK48 ((1ULL << 48) - 1)

int cha_sieve_gate_flags(int s1, int s2, int s3, int s4, int s5)
{
    return (s1 ? CHA_SIEVE_S1 : 0) | (s2 ? CHA_SIEVE_S2 : 0)
         | (s3 ? CHA_SIEVE_S3 : 0) | (s4 ? CHA_SIEVE_S4 : 0)
         | (s5 ? CHA_SIEVE_S5 : 0);
}

int cha_sieve_k_spread(const int *k, int n)
{
    if (!k || n < 1) return -1;
    int lo = 0, hi = 0, seen = 0;
    for (int i = 0; i < n; i++) {
        if (k[i] <= 0) continue;                 /* that walk found no k */
        if (!seen || k[i] < lo) lo = k[i];
        if (!seen || k[i] > hi) hi = k[i];
        seen++;
    }
    return (seen >= 2) ? hi - lo : -1;
}

int cha_sieve_heur_pa16_6(uint64_t pa_x, uint64_t page_pa, size_t page_bytes,
                          uint64_t *out, int max)
{
    if (!out || max < 1 || page_bytes < LINE_BYTES) return -1;

    const uint64_t x_line = pa_x & ~(LINE_BYTES - 1);
    const uint64_t end    = page_pa + (uint64_t)page_bytes;

    /* The first line at or after page_pa whose PA[16:6] equals X's. Clearing
     * PA[16:0] and OR-ing X's PA[16:6] can land BELOW page_pa, hence the
     * single stride correction. */
    uint64_t pa = (page_pa & ~(CHA_SIEVE_HEUR_STRIDE - 1))
                | (x_line & CHA_SIEVE_HEUR_MASK);
    if (pa < page_pa) pa += CHA_SIEVE_HEUR_STRIDE;

    int n = 0;
    for (; pa + LINE_BYTES <= end; pa += CHA_SIEVE_HEUR_STRIDE) {
        if (pa == x_line) continue;              /* X is never its own candidate */
        if (n >= max) return -1;                 /* never truncate silently */
        out[n++] = pa;
    }
    return n;
}

void cha_sieve_hammer_loop(volatile void *line, int k)
{
    volatile uint64_t *w = (volatile uint64_t *)line;
    if (!w) return;
    for (int i = 0; i < k; i++) {
        (void)*w;
        _mm_clflush((void *)w);
        _mm_mfence();
    }
}

int cha_sieve_pick(const uint64_t *ctr, int n, uint64_t min_best,
                   uint64_t min_ratio, uint64_t *best, uint64_t *second)
{
    uint64_t b = 0, s = 0;
    int bi = -1;

    if (ctr && n > 0) {
        for (int i = 0; i < n; i++) {
            if (ctr[i] > b)      { s = b; b = ctr[i]; bi = i; }
            else if (ctr[i] > s) { s = ctr[i]; }
        }
    }
    if (best)   *best   = b;
    if (second) *second = s;

    if (bi < 0 || b == 0)            return -1;
    if (b < min_best)                return -1;
    if (min_ratio && b < min_ratio * s) return -1;
    return bi;
}

int cha_sieve_hammer(plat_cha_t *h, int sock, int slot, int cpu,
                     volatile void *line, int k,
                     uint64_t *best, uint64_t *second)
{
    if (best)   *best   = 0;
    if (second) *second = 0;
    if (!h || !line || k < 1) return -1;
    if (cpu >= 0 && plat_cpu_pin(cpu) != 0) return -1;

    uint64_t a[PLAT_CHA_MAX], b[PLAT_CHA_MAX], d[PLAT_CHA_MAX];

    plat_cha_shutter(h, 1);
    plat_cha_snap_slot(h, sock, slot, a);
    plat_cha_shutter(h, 0);
    cha_sieve_hammer_loop(line, k);
    plat_cha_shutter(h, 1);
    plat_cha_snap_slot(h, sock, slot, b);

    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        uint64_t av = a[i] & MASK48, bv = b[i] & MASK48;
        d[i] = (bv >= av) ? bv - av : 0;
    }
    return cha_sieve_pick(d, PLAT_CHA_MAX, (uint64_t)(k / 4), 2, best, second);
}

int cha_sieve_walk(const cha_sieve_walk_cfg_t *cfg, cha_sieve_walk_res_t *out)
{
    if (!cfg || !cfg->lines || cfg->n < 1 || !cfg->oracle || !out) return -1;

    out->k = -1;

    /* Every candidate starts INVALID, so every load below is a miss that
     * allocates a fresh SF entry. That is the pressure; a hit would apply
     * none and would silently lengthen k. */
    for (int i = 0; i < cfg->n; i++)
        if (cfg->lines[i]) _mm_clflush((const void *)cfg->lines[i]);
    _mm_mfence();
    ls_settle_us(cfg->settle_us);

    const uint64_t o0 = cfg->oracle(cfg->octx);
    out->o0 = o0;
    out->o_end = o0;

    const double   tpns   = host_timer_tsc_per_ns();
    const uint64_t budget = (uint64_t)((double)cfg->settle_us * 1000.0
                                       * (tpns > 0 ? tpns : 2.0));

    const unsigned stride = cfg->stride ? cfg->stride : 1;

    for (int i = 0; i < cfg->n; i++) {
        volatile uint64_t *w = (volatile uint64_t *)cfg->lines[i];
        if (!w) continue;
        _mm_lfence();
        (void)*w;
        _mm_lfence();

        /* Only every @stride-th load is followed by a poll; k is then the
         * index of that poll's load, not of the load that actually evicted. */
        if (((unsigned)(i + 1) % stride) != 0 && i + 1 != cfg->n) continue;

        /* Give the oracle its transport time: the CLST poll thread has to
         * drain a beat, or the CHA counter has to be pread. Break out the
         * moment it moves -- k is the FIRST poll that saw it. */
        uint64_t t0 = host_tsc_begin(), o = o0;
        do {
            o = cfg->oracle(cfg->octx);
            if (o != o0) break;
            _mm_pause();
        } while (host_tsc_end(t0) < budget);

        if (o != o0) { out->k = i + 1; out->o_end = o; return 0; }
        out->o_end = o;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * v2: enumerate from the MEASURED address map, then verify by hammer.
 *
 * These two replace the v1 pair (heur + walk). The heuristic guessed the set
 * from another SKU's constant and the walk paid for that guess with a
 * multi-hour hunt; the map measures both predicates, so a congruent group is
 * arithmetic plus a per-line confirmation. The confirmation is not optional:
 * the model may ENUMERATE, it may not CONCLUDE.
 * -------------------------------------------------------------------------*/

int cha_sieve_enumerate(const plat_addr_map_t *m, void *page_va,
                        size_t page_bytes, uint32_t want_set, int want_cha,
                        int set_lo, int set_hi, uint64_t exclude_id,
                        volatile uint64_t **out, uint64_t *out_id, int max)
{
    if (!m || !page_va || !out || max < 1 || want_cha < 0) return -1;
    if (set_lo < 6 || set_hi < set_lo || set_hi > 30)      return -1;
    if (page_bytes < LINE_BYTES)                           return -1;

    /* Two lines share a set index when they differ only above @set_hi, so the
     * same-set lines of a window are an arithmetic progression: the first id
     * whose set bits equal @want_set, then one stride of 2^(set_hi+1-6) lines
     * at a time. */
    const uint64_t stride = 1ULL << (set_hi + 1 - 6);
    const uint64_t nline  = (uint64_t)page_bytes / LINE_BYTES;
    const uint64_t first  = (uint64_t)want_set << (uint64_t)(set_lo - 6);
    int n = 0;

    for (uint64_t id = first; id < nline && n < max; id += stride) {
        if (id == exclude_id) continue;
        uint64_t pa = m->base_pa + id * LINE_BYTES;
        if (plat_addr_cha_of(m, pa) != want_cha) continue;
        out[n] = (volatile uint64_t *)((char *)page_va + id * LINE_BYTES);
        if (out_id) out_id[n] = id;
        n++;
    }
    return n;
}

int cha_sieve_verify(plat_cha_t *h, int sock, int slot, int cpu,
                     volatile uint64_t *const *lines, const uint64_t *ids,
                     int n, int k, int want_cha, uint64_t page_pa,
                     const plat_addr_map_t *m, FILE *csv)
{
    /* One try, no split -- the historical behaviour, byte for byte. */
    return cha_sieve_verify_ex(h, sock, slot, cpu, lines, ids, n, k, want_cha,
                               page_pa, m, csv, 1, NULL, NULL);
}

int cha_sieve_verify_ex(plat_cha_t *h, int sock, int slot, int cpu,
                        volatile uint64_t *const *lines, const uint64_t *ids,
                        int n, int k, int want_cha, uint64_t page_pa,
                        const plat_addr_map_t *m, FILE *csv,
                        int tries, int *n_wrong, int *n_unresolved)
{
    int ok = 0, wrong = 0, unres = 0;

    if (n_wrong) *n_wrong = 0;
    if (n_unresolved) *n_unresolved = 0;
    if (!h || !lines || n < 1 || k < 1) return -1;
    if (tries < 1) tries = 1;
    if (cpu >= 0 && plat_cpu_pin(cpu) != 0) return -1;

    for (int i = 0; i < n; i++) {
        uint64_t best = 0, second = 0;
        int meas = -1;
        /* Retry ONLY while unresolved.  A localized answer -- right or wrong
         * -- is the measurement, and hammering again until it changes its
         * mind is how a purity check becomes a formality. */
        for (int t = 0; t < tries && meas < 0; t++)
            meas = cha_sieve_hammer(h, sock, slot, -1, lines[i], k,
                                    &best, &second);
        uint64_t id = ids ? ids[i] : 0;
        uint64_t pa = page_pa + id * LINE_BYTES;
        int pred = m ? plat_addr_cha_of(m, pa) : -1;
        if (meas == want_cha)   ok++;
        else if (meas >= 0)     wrong++;
        else                    unres++;
        if (csv)
            fprintf(csv, "%llu,0x%llx,%d,%d,%llu,%llu\n",
                    (unsigned long long)id, (unsigned long long)pa,
                    pred, meas, (unsigned long long)best,
                    (unsigned long long)second);
    }
    if (n_wrong) *n_wrong = wrong;
    if (n_unresolved) *n_unresolved = unres;
    return ok;
}
