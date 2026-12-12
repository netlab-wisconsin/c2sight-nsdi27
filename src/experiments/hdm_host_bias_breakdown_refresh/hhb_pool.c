/**
 * File: src/experiments/hdm_host_bias_breakdown_refresh/hhb_pool.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: See hhb_pool.h.
 */

#include "hhb_pool.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../cxl_corner_pmon_refresh/ccr_plan.h"
#include "coherence/line_state.h"
#include "device/hdm_discover.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"

static uint64_t rnd(uint64_t *s)
{
    uint64_t x = *s ? *s : 0x9E3779B97F4A7C15ull;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1Dull;
}

typedef struct {
    volatile uint64_t *va;
    uint64_t pa;
    uint32_t set_id;
    int ls_cha, rs_cha;
} cand_t;

int hhb_pool_build(const hhb_pool_cfg_t *cfg, hhb_pool_t *out)
{
    if (!cfg || !out || !cfg->cha || cfg->node < 0) return -1;
    memset(out, 0, sizeof(*out));
    out->node        = cfg->node;
    out->probe_rs    = cfg->probe_rs;
    out->want_ls_cha = -1;
    out->want_rs_cha = -1;
    snprintf(out->validation_status, sizeof(out->validation_status), "unbuilt");

    size_t bytes = cfg->arena_bytes ? cfg->arena_bytes : (8ull << 20);
    out->arena = hdm_alloc(bytes, cfg->node);
    if (!out->arena) {
        fprintf(stderr, "hhb_pool: hdm_alloc(%zu B, node %d) failed\n",
                bytes, cfg->node);
        return -1;
    }
    out->arena_bytes = bytes;

    int ncand = cfg->ncand > 0 ? cfg->ncand : 256;
    if ((size_t)ncand > bytes / 4096) ncand = (int)(bytes / 4096);
    cand_t *cand = calloc((size_t)ncand, sizeof(*cand));
    if (!cand) { hdm_free(out->arena, bytes); out->arena = NULL; return -1; }

    /* One candidate per 4 KiB page, with the intra-page offset rotating so the
     * low set-index bits vary too. Every page is faulted, placement-verified
     * and PA-resolved before it can become a candidate: an HDM PA that is not
     * actually on the HDM node would be driven with target_hdm = 1, which is
     * the one mistake on this rig that needs a power cycle. */
    int n = 0;
    for (int i = 0; i < ncand; i++) {
        volatile uint64_t *v = (volatile uint64_t *)
            ((char *)out->arena + (size_t)i * 4096 + (size_t)((i * 64) % 4096));
        *v = 0;
        out->ncand++;
        if (hdm_verify_page((const void *)v, cfg->node) != 0) continue;
        uint64_t pa = plat_virt_to_phys((const void *)v);
        if (!pa) continue;
        int skip = 0;
        for (int k = 0; k < cfg->navoid; k++)
            if (cfg->avoid_pa && (cfg->avoid_pa[k] & ~63ull) == (pa & ~63ull)) skip = 1;
        if (skip) continue;
        cand[n].va     = v;
        cand[n].pa     = pa;
        cand[n].set_id = cfg->map ? plat_addr_set_of(cfg->map, pa) : 0xFFFFFFFFu;
        cand[n].ls_cha = -1;
        cand[n].rs_cha = -1;
        n++;
        out->ncand_hdm++;
    }
    if (n < HHB_POOL_LINES) {
        fprintf(stderr, "hhb_pool: only %d HDM-verified candidates\n", n);
        free(cand);
        out->gate_flags |= CCR_G_TOPOLOGY_MAP;
        snprintf(out->validation_status, sizeof(out->validation_status), "no_pages");
        return 0;
    }

    /* Permute, so a pool is not one contiguous neighbourhood. */
    uint64_t s = cfg->seed ? cfg->seed : 0x4844Dull;
    for (int i = n - 1; i > 0; i--) {
        int j = (int)(rnd(&s) % (uint64_t)(i + 1));
        cand_t t = cand[i]; cand[i] = cand[j]; cand[j] = t;
    }

    /* One pin per socket, then every hammer for that socket: plat_cpu_pin_and_ramp
     * costs a ~2.5 s duty ramp in the worst case, and paying it per line would
     * dominate the build. */
    plat_cpu_pin_and_ramp(cfg->cpu_ls);
    ls_settle_us(2000);
    for (int i = 0; i < n; i++)
        cand[i].ls_cha = plat_addr_cha_probe(cfg->cha, 1, cfg->cha_slot,
                                             cand[i].va, cfg->hammer_k, NULL, NULL);
    if (cfg->probe_rs) {
        /* THE REMOTE SIDE NEEDS A DIFFERENT EVENT, and finding that out is
         * itself a result. Slot 0 is CHA_EV_REQUESTS, a HOME-side counter: for
         * an HDM line the home is on LS, so an RS core's accesses light no RS
         * home counter at all and the probe returns -1 for every line. Slot 1
         * is TOR_INSERTS.IA, which counts at the CHA that FIELDS the local
         * core's request -- the requester-side slice, which is what a snoop
         * from the home would be aimed at. Try the home event first (so a line
         * that really does have an RS home is labelled by it), then fall back,
         * and record which one localized. */
        plat_cpu_pin_and_ramp(cfg->cpu_rs);
        ls_settle_us(2000);
        for (int i = 0; i < n; i++) {
            cand[i].rs_cha = plat_addr_cha_probe(cfg->cha, 0, cfg->cha_slot,
                                                 cand[i].va, cfg->hammer_k,
                                                 NULL, NULL);
            if (cand[i].rs_cha >= 0) { out->rs_slot_home++; continue; }
            cand[i].rs_cha = plat_addr_cha_probe(cfg->cha, 0, cfg->cha_slot + 1,
                                                 cand[i].va, cfg->hammer_k,
                                                 NULL, NULL);
            if (cand[i].rs_cha >= 0) out->rs_slot_ia++;
        }
        plat_cpu_pin_and_ramp(cfg->cpu_ls);
    }

    /* ---- grouping, in the order ds section 3 allows ---------------------- */
    long pair_hist[PLAT_CHA_MAX][PLAT_CHA_MAX];
    long ls_hist[PLAT_CHA_MAX];
    memset(pair_hist, 0, sizeof(pair_hist));
    memset(ls_hist, 0, sizeof(ls_hist));
    for (int i = 0; i < n; i++) {
        if (cand[i].ls_cha >= 0 && cand[i].ls_cha < PLAT_CHA_MAX) {
            ls_hist[cand[i].ls_cha]++;
            if (cand[i].rs_cha >= 0 && cand[i].rs_cha < PLAT_CHA_MAX)
                pair_hist[cand[i].ls_cha][cand[i].rs_cha]++;
        }
    }

    int want_ls = -1, want_rs = -1;
    long best = 0;
    if (cfg->probe_rs) {
        for (int a = 0; a < PLAT_CHA_MAX; a++)
            for (int b = 0; b < PLAT_CHA_MAX; b++)
                if (pair_hist[a][b] > best) { best = pair_hist[a][b]; want_ls = a; want_rs = b; }
        if (best < HHB_POOL_LINES) { want_ls = -1; want_rs = -1; }
    }
    if (want_ls < 0) {
        best = 0;
        for (int a = 0; a < PLAT_CHA_MAX; a++)
            if (ls_hist[a] > best) { best = ls_hist[a]; want_ls = a; }
        if (best < HHB_POOL_LINES) want_ls = -1;
    }
    snprintf(out->validation_status, sizeof(out->validation_status), "%s",
             want_rs >= 0 ? "cha_pair" : want_ls >= 0 ? "ls_grouped" : "per_pa");
    out->want_ls_cha = want_ls;
    out->want_rs_cha = want_rs;

    /* ---- fill: distinct sets, and the grouping the status just claimed --- */
    uint32_t seen[HHB_POOL_LINES];
    int nseen = 0;
    for (int i = 0; i < n && out->nline < HHB_POOL_LINES; i++) {
        if (want_ls >= 0 && cand[i].ls_cha != want_ls) continue;
        if (want_rs >= 0 && cand[i].rs_cha != want_rs) continue;
        if (want_ls < 0 && cand[i].ls_cha < 0) continue;
        int dup = 0;
        for (int k = 0; k < nseen; k++) if (seen[k] == cand[i].set_id) dup = 1;
        if (dup && cand[i].set_id != 0xFFFFFFFFu) continue;
        hhb_line_t *L = &out->line[out->nline];
        L->line_id = out->nline;
        L->va      = cand[i].va;
        L->pa      = cand[i].pa;
        L->ls_cha  = cand[i].ls_cha;
        L->rs_cha  = cand[i].rs_cha;
        L->set_id  = cand[i].set_id;
        L->hdm_ok  = 1;
        seen[nseen++] = cand[i].set_id;
        out->nline++;
    }
    free(cand);

    /* The CHA SET the pool actually occupies on each socket. A grouped pool has
     * one member; a per_pa pool has several, and summing occupancy and inserts
     * over exactly those slices is still one honest ratio -- what it is not is
     * "one slice", which is why the set is recorded rather than hidden. */
    for (int i = 0; i < out->nline; i++) {
        int c = out->line[i].ls_cha;
        if (c >= 0 && c < PLAT_CHA_MAX && !out->ls_set[c]) {
            out->ls_set[c] = 1; out->ls_nset++;
        }
        c = out->line[i].rs_cha;
        if (c >= 0 && c < PLAT_CHA_MAX && !out->rs_set[c]) {
            out->rs_set[c] = 1; out->rs_nset++;
        }
    }

    snprintf(out->pool_id, sizeof(out->pool_id), "HDM_ls%d_rs%d_%s_%012" PRIx64,
             out->want_ls_cha, out->want_rs_cha,
             cfg->probe_rs ? "probed" : "virgin",
             out->nline ? out->line[0].pa : (uint64_t)0);

    fprintf(stderr, "hhb_pool: RS localization: %d line(s) by the home event, "
                    "%d by TOR_INSERTS.IA; LS slices %d, RS slices %d\n",
            out->rs_slot_home, out->rs_slot_ia, out->ls_nset, out->rs_nset);
    if (out->nline < HHB_POOL_LINES) {
        fprintf(stderr, "hhb_pool: only %d/%d lines (%s, ls_cha %d rs_cha %d) -- "
                        "an under-filled pool is REFUSED, not shrunk\n",
                out->nline, HHB_POOL_LINES, out->validation_status,
                out->want_ls_cha, out->want_rs_cha);
        out->gate_flags |= CCR_G_TOPOLOGY_MAP;
    }
    if (want_ls < 0) out->gate_flags |= CCR_G_TOPOLOGY_MAP;
    fprintf(stderr, "hhb_pool: node %d, %d/%d candidates on HDM, %d lines, "
                    "grouping=%s ls_cha=%d rs_cha=%d\n",
            cfg->node, out->ncand_hdm, out->ncand, out->nline,
            out->validation_status, out->want_ls_cha, out->want_rs_cha);
    return 0;
}

void hhb_pool_free(hhb_pool_t *p)
{
    if (!p || !p->arena) return;
    hdm_free(p->arena, p->arena_bytes);
    p->arena = NULL;
    p->nline = 0;
}

int hhb_pool_lines(const hhb_pool_t *p, volatile uint64_t **out, int max)
{
    if (!p || !out || max < p->nline) return -1;
    for (int i = 0; i < p->nline; i++) out[i] = p->line[i].va;
    return p->nline;
}

int hhb_pool_verified(const hhb_pool_t *p)
{
    if (!p || p->nline != HHB_POOL_LINES) return 0;
    for (int i = 0; i < p->nline; i++) {
        if (!p->line[i].hdm_ok) return 0;
        /* Every line must have a MEASURED requester slice. A pool that could
         * not be grouped onto one is still usable -- the window sums the
         * slices it does occupy -- but a line whose slice is unknown is not:
         * its counts would land in the leak control. */
        if (p->line[i].ls_cha < 0) return 0;
        if (p->want_ls_cha >= 0 && p->line[i].ls_cha != p->want_ls_cha) return 0;
        for (int k = 0; k < i; k++)
            if (p->line[k].set_id == p->line[i].set_id) return 0;
    }
    return 1;
}
