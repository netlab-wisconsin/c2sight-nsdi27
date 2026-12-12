/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_pool.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: See ccr_pool.h.
 */

#include "ccr_pool.h"
#include "ccr_walk.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../cha_imc_bottleneck/gd_map.h"
#include "../imc_pa_mapping/ipm_class.h"
#include "../imc_pa_mapping/ipm_vector.h"
#include "coherence/line_state.h"
#include "platform/plat_cpu.h"

/* xorshift64*, so a pool is reproducible from the seed in the manifest. */
static uint64_t rnd(uint64_t *s)
{
    uint64_t x = *s ? *s : 0x9E3779B97F4A7C15ull;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1Dull;
}

static volatile uint64_t *va_of(const plat_chunk_t *c, uint64_t pa)
{
    return (volatile uint64_t *)((char *)c->virt + (pa - c->phys));
}

/* One classifier window on @va/@pa. Returns the dominant iMC box slot, or -1.
 * @purity and @m2m_box (may be NULL) carry the confidence and the cross-check.
 *
 * This is ALSO the run's DRAM positive control: RdCurr (device) or
 * clflush+load (host) forces the line to be served from memory every
 * iteration, so a healthy machine puts ~1 CAS read per op on one box. ds
 * section 3.2 keeps it labelled `control_dram_classifier` and forbids letting
 * it stand in for the matrix's cold-I corner. */
static int classify(const ccr_pool_cfg_t *cfg, volatile uint64_t *va,
                    uint64_t pa, double *purity, int *m2m_box,
                    int64_t *cas_rd, int64_t *m2m_rd, uint64_t *ops)
{
    /* OPEN THE SHUTTER FIRST. plat_addr_cha_probe() brackets its hammer with
     * the PMON freeze and leaves MSR 0x2ff0 SET, and that bit gates the perf
     * uncore boxes exactly like the CHA MSR counters (plat_pmon_imc.h, GLOBAL
     * FREEZE GOTCHA). Classifying under a closed shutter reads 0 CAS on every
     * box, so ipm_vec_dominant() finds no dominant box and every candidate is
     * rejected -- which looks like "the DRAM classifier is not confident" and
     * is really "the counters were switched off". Measured 2026-09-08. */
    plat_cha_shutter(cfg->cha, 0);

    ipm_class_t c;
    memset(&c, 0, sizeof(c));
    c.actor     = cfg->tgen ? IPM_ACT_DEV : IPM_ACT_HOST;
    c.tg        = cfg->tgen;
    c.dev_hint  = TGEN_HINT_RD_NC;
    c.ops       = cfg->class_ops ? cfg->class_ops : 2000;
    c.host_cpu  = cfg->probe_cpu_home;
    c.imc       = cfg->imc;
    c.m2m       = cfg->m2m;
    c.settle_us = cfg->settle_us > 0 ? cfg->settle_us : 200;

    ipm_cell_t cell;
    memset(&cell, 0, sizeof(cell));
    if (ipm_class_run(&c, va, pa, &cell) != 0) {
        fprintf(stderr, "ccr_pool: ipm_class_run failed outright (pa 0x%" PRIx64
                        ")\n", pa);
        return -1;
    }
    if (cell.rc != 0 || cell.completed_ops == 0)
        fprintf(stderr, "ccr_pool: classifier pa=0x%" PRIx64 " rc=%d ops=%llu "
                        "cycles=%u actor=%s hint=0x%x\n", pa, cell.rc,
                        (unsigned long long)cell.completed_ops, cell.dev_cycles,
                        ipm_actor_name(c.actor), c.dev_hint);

    ipm_vec_net(&cell.vec);
    int64_t dom = 0, run = 0;
    int box = ipm_vec_dominant(&cell.vec, &dom, &run);
    if (purity)  *purity  = ipm_vec_purity(&cell.vec);
    if (m2m_box) *m2m_box = cell.m2m_dom;
    if (cas_rd)  *cas_rd  = dom;
    if (m2m_rd)  *m2m_rd  = (cell.m2m_dom >= 0) ? cell.m2m_net[cell.m2m_dom] : 0;
    if (ops)     *ops     = cell.completed_ops;
    return box;
}

int ccr_pool_build(const ccr_pool_cfg_t *cfg, ccr_pool_t *out)
{
    if (!cfg || !out || !cfg->map || !cfg->cha || !cfg->imc) return -1;

    memset(out, 0, sizeof(*out));
    out->home      = cfg->home;
    out->home_node = cfg->home_node;
    out->want_cha  = cfg->want_cha;
    out->want_box  = cfg->want_box;
    out->seed_box  = -1;

    uint64_t bytes = cfg->arena_bytes ? cfg->arena_bytes : (32ull << 20);
    if (plat_buf_alloc(&out->buf, bytes, cfg->home_node, cfg->page) != 0) {
        fprintf(stderr, "ccr_pool: arena %llu B on node %d (%s pages) failed\n",
                (unsigned long long)bytes, cfg->home_node,
                plat_page_name(cfg->page));
        return -1;
    }

    /* ---- one measured CHA anchor per physically contiguous chunk -------- */
    plat_cpu_pin_and_ramp(cfg->probe_cpu_home);
    int home_sock = (cfg->home == CCR_HOME_LS) ? 1 : 0;

    /* MOVE THE MAP ONTO EACH WINDOW THE WAY EVERY OTHER CONSUMER DOES:
     * archived low table, MEASURED base. plat_addr_map_rebase() needs a fitted
     * high table (c0 >= 0) and the map this rig ships
     * (log/addr_map/nail_mnode3_final_20260822_034525) has none, so a rebase
     * would decline every window and the pool would come up empty. The low
     * table is the same in every window on this part (cha_hash_verify
     * 2026-08-22: residual 0 over 245 windows), which is what makes the copy
     * legal; the base is never assumed. */
    enum { MAXCHUNK = 64 };
    plat_addr_map_t cmap[MAXCHUNK];
    int cmap_ok[MAXCHUNK];
    size_t nch = out->buf.nchunks < MAXCHUNK ? out->buf.nchunks : MAXCHUNK;

    for (size_t ci = 0; ci < nch; ci++) {
        const plat_chunk_t *ch = &out->buf.chunks[ci];
        cmap_ok[ci] = 0;
        cmap[ci] = *cfg->map;
        cmap[ci].base_pa  = ch->phys;
        cmap[ci].base_cha = -1;
        cmap[ci].sock     = home_sock;

        /* A hammer inside a writeback storm reads noise, not a slice: touch
         * the window sparsely and let the uncore drain first. */
        for (uint64_t off = 0; off < ch->bytes; off += (2ull << 20))
            *(volatile uint64_t *)((char *)ch->virt + off) = off;
        ls_settle_us(5000);

        int base = -1;
        for (int a = 0; a < 3 && base < 0; a++)
            base = plat_addr_cha_probe(cfg->cha, home_sock, cfg->cha_slot,
                                       (volatile uint64_t *)ch->virt,
                                       cfg->hammer_k, NULL, NULL);
        fprintf(stderr, "ccr_pool: chunk %zu pa0=0x%" PRIx64 " bytes=%zu "
                        "base_cha=%d (sock %d)\n", ci, ch->phys, ch->bytes,
                        base, home_sock);
        if (base < 0) continue;
        cmap[ci].base_cha = base;
        cmap_ok[ci] = 1;
    }

    /* Fix the slice ONCE, over the WHOLE arena. --pool-cha names it (ds
     * section 3.1 prefers CHA 15); with -1 we take the most-predicted slice,
     * which is simply the one with the most lines to choose 16 from. Leaving
     * it open per line would accept a mixed-slice pool, and every "same home
     * CHA" claim downstream would be false. */
    int want_cha = cfg->want_cha;
    if (want_cha < 0) {
        long hist[PLAT_CHA_MAX];
        memset(hist, 0, sizeof(hist));
        for (size_t ci = 0; ci < nch; ci++) {
            if (!cmap_ok[ci]) continue;
            const plat_chunk_t *ch = &out->buf.chunks[ci];
            for (uint64_t off = 0; off + 64 <= ch->bytes; off += 64) {
                int pr = plat_addr_cha_of(&cmap[ci], ch->phys + off);
                if (pr >= 0 && pr < PLAT_CHA_MAX) hist[pr]++;
            }
        }
        int best = 0;
        for (int c = 1; c < PLAT_CHA_MAX; c++) if (hist[c] > hist[best]) best = c;
        want_cha = best;
    }
    out->want_cha = want_cha;

    /* The candidate list: every line of the arena that PREDICTS want_cha, up
     * to the cap. A prediction is a candidate, never a verification -- each
     * one that survives is hammered and classified below. */
    typedef struct { volatile uint64_t *va; uint64_t pa; } cand_t;
    enum { MAXC = 8192 };
    cand_t *cand = calloc(MAXC, sizeof(*cand));
    if (!cand) { plat_buf_free(&out->buf); return -1; }
    int ncand = 0;

    for (size_t ci = 0; ci < nch && ncand < MAXC; ci++) {
        if (!cmap_ok[ci]) continue;
        const plat_chunk_t *ch = &out->buf.chunks[ci];
        for (uint64_t off = 0; off + 64 <= ch->bytes && ncand < MAXC; off += 64) {
            uint64_t pa = ch->phys + off;
            if (plat_addr_cha_of(&cmap[ci], pa) != want_cha) continue;
            cand[ncand].va = va_of(ch, pa);
            cand[ncand].pa = pa;
            ncand++;
        }
    }

    fprintf(stderr, "ccr_pool: home=%s want_cha=%d -> %d candidate lines "
                    "from %zu chunk(s)\n", ccr_home_label(cfg->home), want_cha,
            ncand, nch);
    if (ncand == 0) {
        fprintf(stderr, "ccr_pool: no candidate line predicted CHA %d\n",
                want_cha);
        free(cand);
        out->gate_flags |= CCR_G_TOPOLOGY_MAP;
        return 0;
    }

    /* Permute so the 16 do not all come from one 4 KiB neighbourhood. */
    uint64_t s = cfg->seed ? cfg->seed : 0xC0FFEEull;
    for (int i = ncand - 1; i > 0; i--) {
        int j = (int)(rnd(&s) % (uint64_t)(i + 1));
        cand_t t = cand[i]; cand[i] = cand[j]; cand[j] = t;
    }

    /* ---- the iMC seed, and the model it anchors ------------------------- */
    gd_map_t gm;
    gd_map_init_ds(&gm);

    int want_box = cfg->want_box;
    for (int i = 0; i < ncand && out->seed_box < 0; i++) {
        double pur = 0.0;
        int m2mb = -1;
        int64_t cas = 0, m2m = 0;
        uint64_t ops = 0;
        int box = classify(cfg, cand[i].va, cand[i].pa, &pur, &m2mb,
                           &cas, &m2m, &ops);
        if (box < 0 || pur < IPM_PURITY_SINGLE) continue;
        out->seed_pa     = cand[i].pa;
        out->seed_box    = box;
        out->seed_purity = pur;
        out->seed_cas_rd = cas;
        out->seed_m2m_rd = m2m;
        out->seed_ops    = ops;
    }
    if (out->seed_box < 0) {
        fprintf(stderr, "ccr_pool: the DRAM classifier never produced a "
                        "confident box -- G_POSITIVE cannot pass\n");
        free(cand);
        out->gate_flags |= CCR_G_TOPOLOGY_MAP | CCR_G_POSITIVE;
        return 0;
    }
    if (gd_map_set_seed(&gm, out->seed_pa, out->seed_box) != 0) {
        free(cand);
        out->gate_flags |= CCR_G_TOPOLOGY_MAP;
        return 0;
    }
    if (want_box < 0) want_box = out->seed_box;
    out->want_box = want_box;

    if (cfg->walk) {
        int found = 0;
        for (size_t ci = 0; ci < nch && !found; ci++) {
            const plat_chunk_t *ch = &out->buf.chunks[ci];
            if (!cmap_ok[ci] || ccr_walk_choose(&cmap[ci], &gm, want_cha,
                    want_box, ch->phys, ch->bytes, &out->walk)) continue;
            ncand = CCR_POOL_LINES;
            for (int i = 0; i < ncand; i++) {
                cand[i].pa = plat_walk_addr(&out->walk, (uint32_t)i, 0);
                cand[i].va = va_of(ch, cand[i].pa);
            }
            found = 1;
        }
        if (!found) {
            fprintf(stderr, "ccr_pool: no allocated sixteen-set walk family\n");
            free(cand);
            out->gate_flags |= CCR_G_TOPOLOGY_MAP;
            return 0;
        }
    }

    /* ---- fill the pool: predict, then VERIFY every line ------------------ */
    uint32_t seen_set[CCR_POOL_LINES];
    int nset = 0;
    long rej_box = 0, rej_set = 0, rej_dup = 0, rej_cha = 0, rej_class = 0;

    for (int i = 0; i < ncand && out->nline < CCR_POOL_LINES; i++) {
        if (gd_map_box_of(&gm, cand[i].pa) != want_box) { rej_box++; continue; }

        uint32_t sid = plat_addr_set_of(cfg->map, cand[i].pa);
        if (sid == 0xFFFFFFFFu) { rej_set++; continue; }  /* range not verified */
        int dup = 0;
        for (int k = 0; k < nset; k++) if (seen_set[k] == sid) dup = 1;
        if (dup) { rej_dup++; continue; }         /* ds section 3.1: DIFFERENT sets */

        int cha_home = plat_addr_cha_probe(cfg->cha, home_sock, cfg->cha_slot,
                                           cand[i].va, cfg->hammer_k, NULL, NULL);
        if (cha_home < 0 || cha_home != want_cha) { rej_cha++; continue; }

        /* Classify, and RETRY a line whose label is right but whose window was
         * noisy. G_TOPOLOGY_MAP wants every pool line at purity >= 0.95, and
         * ccr_pool_purity() reports the MINIMUM -- so one blip in one window
         * would otherwise condemn a whole pool whose median purity is 1.000
         * (measured 2026-09-08: RS pool, 15 lines at 1.000 and one at 0.448).
         * The right response to a noisy window is another window, and if the
         * line will not settle, the next CANDIDATE -- not a weaker gate. */
        double pur = 0.0;
        int m2mb = -1, box = -1;
        for (int try = 0; try < 3; try++) {
            double p1 = 0.0;
            int b1 = -1;
            int bb = classify(cfg, cand[i].va, cand[i].pa, &p1, &b1,
                              NULL, NULL, NULL);
            if (p1 > pur) { pur = p1; box = bb; m2mb = b1; }
            if (bb == want_box && p1 >= IPM_PURITY_SINGLE) { box = bb; break; }
        }
        if (box != want_box || pur < IPM_PURITY_SINGLE) { rej_class++; continue; }

        ccr_line_t *L = &out->line[out->nline];
        L->line_id      = out->nline;
        L->va           = cand[i].va;
        L->pa           = cand[i].pa;
        L->cha_home     = cha_home;
        L->cha_req      = -1;   /* filled by the second pass below */
        L->set_id       = sid;
        L->imc_box      = box;
        L->imc_box_id   = plat_imc_box_id(cfg->imc, box);
        L->m2m_box      = m2mb;
        L->cha_verified = 1;
        L->imc_verified = 1;
        L->purity       = pur;
        seen_set[nset++] = sid;
        out->nline++;
    }

    fprintf(stderr, "ccr_pool: fill %s: kept %d, rejected box=%ld set=%ld "
                    "dup_set=%ld cha=%ld classify=%ld (seed box %d)\n",
            ccr_home_label(cfg->home), out->nline, rej_box, rej_set, rej_dup,
            rej_cha, rej_class, out->seed_box);

    free(cand);

    /* The requester side's own index for each accepted line. Recorded, never
     * used to select -- "the same index on both sockets" is a fact to report,
     * not a selection rule. It runs as its OWN pass over the sixteen so the
     * fill loop does not pay a cross-socket pin and ramp per candidate: the
     * ramp is a ~2.5 s duty cycle in the worst case, and paying it hundreds of
     * times would dominate the build. */
    if (out->nline > 0) {
        plat_cpu_pin_and_ramp(cfg->probe_cpu_ls);
        for (int i = 0; i < out->nline; i++)
            out->line[i].cha_req =
                plat_addr_cha_probe(cfg->cha, 1, cfg->cha_slot,
                                    out->line[i].va, cfg->hammer_k, NULL, NULL);
        plat_cpu_pin_and_ramp(cfg->probe_cpu_home);
    }

    snprintf(out->pool_id, sizeof(out->pool_id), "%s_cha%d_box%d_%016" PRIx64,
             ccr_home_label(out->home), out->want_cha, out->want_box,
             out->buf.nchunks ? out->buf.chunks[0].phys : (uint64_t)0);

    if (out->nline < CCR_POOL_LINES) {
        fprintf(stderr, "ccr_pool: only %d/%d lines on (cha %d, box %d) -- "
                        "an under-filled bucket is REFUSED, not shrunk\n",
                out->nline, CCR_POOL_LINES, out->want_cha, out->want_box);
        out->gate_flags |= CCR_G_TOPOLOGY_MAP;
    }
    if (ccr_pool_purity(out) < IPM_PURITY_SINGLE)
        out->gate_flags |= CCR_G_TOPOLOGY_MAP;
    return 0;
}

void ccr_pool_free(ccr_pool_t *p)
{
    if (!p) return;
    plat_buf_free(&p->buf);
    p->nline = 0;
}

int ccr_pool_lines(const ccr_pool_t *p, volatile uint64_t **out, int max)
{
    if (!p || !out || max < p->nline) return -1;
    for (int i = 0; i < p->nline; i++) out[i] = p->line[i].va;
    return p->nline;
}

double ccr_pool_purity(const ccr_pool_t *p)
{
    if (!p || p->nline <= 0) return 0.0;
    double lo = 1.0;
    for (int i = 0; i < p->nline; i++)
        if (p->line[i].purity < lo) lo = p->line[i].purity;
    return lo;
}

int ccr_pool_verified(const ccr_pool_t *p)
{
    if (!p || p->nline != CCR_POOL_LINES) return 0;
    for (int i = 0; i < p->nline; i++) {
        if (!p->line[i].cha_verified || !p->line[i].imc_verified) return 0;
        if (p->line[i].cha_home != p->want_cha) return 0;
        if (p->line[i].imc_box  != p->want_box) return 0;
        for (int j = 0; j < i; j++)
            if (p->line[j].set_id == p->line[i].set_id) return 0;
    }
    return 1;
}
