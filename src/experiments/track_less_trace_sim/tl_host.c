/* tl_host.c — the host's state: a finite snoop filter with recall
 * reservations, a metadata-only LLC, the unbounded in-memory directory, the
 * TOR ledger, and one FIFO per queue_group the profile declares.
 *
 * ds s3.2.1 is the contract, and the load-bearing sentence is this one: a full
 * SF set does NOT drop a tag.  It picks a victim, marks the way `evicting`
 * (the old entry is still LIVE), reserves the way for the requester, and the
 * way is reusable only after the recall's tl_sf_remove.  A request that finds
 * every way of its set locked parks in that set's unbounded pending queue.
 * `live + reserved <= ways` per set is the invariant, and it is asserted.
 *
 * NOTHING here schedules.  Every entry point takes `now` from the engine and
 * only integrates occupancy forward to it. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <math.h>

#include "tl_host.h"

/* Plan D12's binning, applied to TOR residency as well as access latency:
 * 2^(1/8) per bin, so a p95 read off the bin edge is within 9 %% rather than
 * within a factor of two. */
int tl_res_bin(tl_tick_t ticks)
{
    if (!ticks) return 0;
    int b = (int)(8.0 * log2((double)ticks));
    if (b < 0) b = 0;
    if (b >= TL_RES_BINS) b = TL_RES_BINS - 1;
    return b;
}

/* The upper edge of @bin, in ticks -- what a percentile read off the histogram
 * reports.  Bin 0 is [0, 1). */
double tl_res_bin_upper_ticks(int bin)
{
    if (bin <= 0) return 1.0;
    return pow(2.0, (double)(bin + 1) / 8.0);
}


const char *const tl_torclass_name[TL_TORCLASS_N] = { "PRQ", "RRQ", "IPQ" };

/* ---------------------------------------------------------------- helpers */

static uint64_t xorshift64(uint64_t *s)
{
    uint64_t x = *s ? *s : 0x9e3779b97f4a7c15ULL;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    *s = x;
    return x;
}

static int need_u64(const tl_profile_t *p, const char *key, uint64_t *out)
{
    if (tl_profile_kv_u64(p, key, out) == 0) return 0;
    fprintf(stderr, "tl_host: host_profile.kv is missing or has a bad '%s' "
                    "(ds s7.3: the geometry may not be abbreviated)\n", key);
    return -1;
}

static int need_str(const tl_profile_t *p, const char *key, const char **out)
{
    const char *v = tl_profile_kv(p, key);
    if (v) { *out = v; return 0; }
    fprintf(stderr, "tl_host: host_profile.kv is missing '%s'\n", key);
    return -1;
}

static void idq_push(tl_idq_t *q, uint64_t id)
{
    if (q->n == q->cap) {
        size_t nc = q->cap ? q->cap * 2 : 4;
        uint64_t *ni = (uint64_t *)realloc(q->ids, nc * sizeof *ni);
        if (!ni) { fprintf(stderr, "tl_host: out of memory growing an SF pending queue\n"); abort(); }
        /* un-rotate so head is 0 again */
        if (q->head) {
            uint64_t *tmp = (uint64_t *)malloc(q->n * sizeof *tmp);
            if (!tmp) { fprintf(stderr, "tl_host: out of memory\n"); abort(); }
            memcpy(tmp, ni + q->head, (q->n - q->head) * sizeof *tmp);
            memcpy(tmp + (q->n - q->head), ni, q->head * sizeof *tmp);
            memcpy(ni, tmp, q->n * sizeof *tmp);
            free(tmp);
            q->head = 0;
        }
        q->ids = ni; q->cap = nc;
    }
    q->ids[(q->head + q->n) % q->cap] = id;
    q->n++;
}

static uint64_t idq_pop(tl_idq_t *q)
{
    if (!q->n) return 0;
    uint64_t v = q->ids[q->head];
    q->head = (q->head + 1) % q->cap;
    q->n--;
    return v;
}

/* ---------------------------------------------------------------- init */

static int cha_add_fifo(tl_cha_t *c, const char *group, tl_tick_t enq, tl_tick_t deq)
{
    for (int i = 0; i < c->n_fifo; i++)
        if (!strcmp(c->fifo_group[i], group)) return 0;      /* same group -> one FIFO */
    int n = c->n_fifo + 1;
    tl_fifo_t *nf = (tl_fifo_t *)realloc(c->fifo, (size_t)n * sizeof *nf);
    char (*ng)[32] = (char (*)[32])realloc(c->fifo_group, (size_t)n * sizeof *ng);
    if (!nf || !ng) { free(nf ? nf : c->fifo); return -1; }
    c->fifo = nf; c->fifo_group = ng;
    char id[80];
    snprintf(id, sizeof id, "%s/cha%d/%s", tl_sock_name[c->sock], c->id, group);
    tl_fifo_init(&c->fifo[c->n_fifo], id, enq, deq);
    snprintf(c->fifo_group[c->n_fifo], 32, "%s", group);
    c->n_fifo = n;
    return 0;
}

int tl_host_init(tl_host_t *h, const tl_profile_t *p, const tl_addr_map_t *a)
{
    memset(h, 0, sizeof *h);
    h->prof = p; h->addr = a;
    uint64_t v;
    static const char *const CHA_KEY[TL_SOCK_N] = { "n_cha_ls", "n_cha_rs" };
    static const char *const IMC_KEY[TL_SOCK_N] = { "n_imc_ls", "n_imc_rs" };
    uint64_t sf_sets = 0, sf_ways = 0, sf_seed = 0, llc_sets = 0, llc_ways = 0;
    const char *sf_repl = NULL, *llc_repl = NULL;
    if (need_u64(p, "sf_sets", &sf_sets) || need_u64(p, "sf_ways", &sf_ways) ||
        need_u64(p, "sf_seed", &sf_seed) || need_u64(p, "llc_sets", &llc_sets) ||
        need_u64(p, "llc_ways", &llc_ways) ||
        need_str(p, "sf_replacement", &sf_repl) || need_str(p, "llc_replacement", &llc_repl) ||
        need_u64(p, "dir_update_on_device_fill", &v)) goto fail;
    h->dir_update_on_device_fill = (int)v;
    if (need_u64(p, "dir_clear_on_clean_evict", &v)) goto fail;
    h->dir_clear_on_clean_evict = (int)v;
    if (!sf_sets || !sf_ways || !llc_sets || !llc_ways) {
        fprintf(stderr, "tl_host: sf/llc geometry must be non-zero\n");
        goto fail;
    }
    if (strcmp(llc_repl, "lru")) {
        fprintf(stderr, "tl_host: llc_replacement '%s' -- only 'lru' is implemented (D14)\n", llc_repl);
        goto fail;
    }
    int sf_policy;
    if (!strcmp(sf_repl, "lru"))         sf_policy = 0;
    else if (!strcmp(sf_repl, "random")) sf_policy = 1;
    else {
        fprintf(stderr, "tl_host: sf_replacement '%s' not in {lru,random}\n", sf_repl);
        goto fail;
    }

    for (int s = 0; s < TL_SOCK_N; s++) {
        if (need_u64(p, CHA_KEY[s], &v)) goto fail;
        h->n_cha[s] = (int)v;
        if (need_u64(p, IMC_KEY[s], &v)) goto fail;
        h->n_imc[s] = (int)v;
        if (h->n_cha[s] <= 0 || h->n_imc[s] <= 0) {
            fprintf(stderr, "tl_host: %s / %s must be positive\n", CHA_KEY[s], IMC_KEY[s]);
            goto fail;
        }
        h->cha[s] = (tl_cha_t *)calloc((size_t)h->n_cha[s], sizeof *h->cha[s]);
        h->imc[s] = (tl_imc_t *)calloc((size_t)h->n_imc[s], sizeof *h->imc[s]);
        if (!h->cha[s] || !h->imc[s]) goto fail;
        for (int i = 0; i < h->n_cha[s]; i++) {
            tl_cha_t *c = &h->cha[s][i];
            c->sock = (tl_sock_t)s; c->id = i;
            c->sf_sets = (uint32_t)sf_sets; c->sf_ways = (uint32_t)sf_ways;
            c->sf_policy = sf_policy;
            c->sf_rng = sf_seed + (uint64_t)(s * 1024 + i) * 0x9e3779b97f4a7c15ULL;
            c->sf = (tl_sf_way_t *)calloc((size_t)sf_sets * sf_ways, sizeof *c->sf);
            c->sf_pending = (tl_idq_t *)calloc((size_t)sf_sets, sizeof *c->sf_pending);
            c->llc_sets = (uint32_t)llc_sets; c->llc_ways = (uint32_t)llc_ways;
            c->llc = (tl_llc_way_t *)calloc((size_t)llc_sets * llc_ways, sizeof *c->llc);
            if (!c->sf || !c->sf_pending || !c->llc) goto fail;
            c->stamp_clock = 1;
        }
        for (int i = 0; i < h->n_imc[s]; i++) { h->imc[s][i].sock = (tl_sock_t)s; h->imc[s][i].id = i; }
    }

    /* One FIFO per (socket, CHA, queue_group) the profile declares with
     * instance "cha*", and rd/wr per iMC.  Two operations that name the same
     * queue_group SHARE the FIFO: ds s3.6 -- splitting a function in two must
     * not hand the model twice the service bandwidth. */
    for (size_t r = 0; r < p->n_rows; r++) {
        const tl_mod_row_t *row = &p->rows[r];
        if (!row->queued) continue;
        for (int s = 0; s < TL_SOCK_N; s++) {
            if (!(row->sock_mask & (1u << s))) continue;
            tl_tick_t enq = (tl_tick_t)row->enq_iv_cycles * TL_TICKS_PER_CYCLE;
            tl_tick_t deq = (tl_tick_t)row->deq_iv_cycles * TL_TICKS_PER_CYCLE;
            if (!strcmp(row->instance, "cha*")) {
                for (int i = 0; i < h->n_cha[s]; i++)
                    if (cha_add_fifo(&h->cha[s][i], row->queue_group, enq, deq)) goto fail;
            } else if (!strcmp(row->instance, "imc*")) {
                int is_wr = !strcmp(row->module_id, "imc_write");
                for (int i = 0; i < h->n_imc[s]; i++) {
                    tl_imc_t *m = &h->imc[s][i];
                    char id[80];
                    snprintf(id, sizeof id, "%s/imc%d/%s", tl_sock_name[s], i, row->queue_group);
                    tl_fifo_init(is_wr ? &m->wr : &m->rd, id, enq, deq);
                }
            } else {
                fprintf(stderr, "tl_host: queued row %s/%s has instance '%s'; only cha* and imc* "
                                "are instantiated\n", row->module_id, row->operation, row->instance);
                goto fail;
            }
        }
    }
    /* imc_read and imc_write sharing one queue_group means one service port. */
    {
        const tl_mod_row_t *rd = NULL, *wr = NULL;
        for (size_t r = 0; r < p->n_rows; r++) {
            if (!strcmp(p->rows[r].module_id, "imc_read"))  rd = &p->rows[r];
            if (!strcmp(p->rows[r].module_id, "imc_write")) wr = &p->rows[r];
        }
        int shared = rd && wr && !strcmp(rd->queue_group, wr->queue_group);
        for (int s = 0; s < TL_SOCK_N; s++)
            for (int i = 0; i < h->n_imc[s]; i++) h->imc[s][i].shared = shared;
    }
    return 0;
fail:
    tl_host_free(h);
    return -1;
}

void tl_host_free(tl_host_t *h)
{
    if (!h) return;
    for (int s = 0; s < TL_SOCK_N; s++) {
        if (h->cha[s]) {
            for (int i = 0; i < h->n_cha[s]; i++) {
                tl_cha_t *c = &h->cha[s][i];
                for (int f = 0; f < c->n_fifo; f++) tl_fifo_free(&c->fifo[f]);
                free(c->fifo); free(c->fifo_group);
                if (c->sf_pending)
                    for (uint32_t k = 0; k < c->sf_sets; k++) free(c->sf_pending[k].ids);
                free(c->sf); free(c->sf_pending); free(c->llc);
            }
            free(h->cha[s]);
        }
        if (h->imc[s]) {
            for (int i = 0; i < h->n_imc[s]; i++) {
                tl_fifo_free(&h->imc[s][i].rd);
                if (!h->imc[s][i].shared) tl_fifo_free(&h->imc[s][i].wr);
            }
            free(h->imc[s]);
        }
        h->cha[s] = NULL; h->imc[s] = NULL;
    }
    free(h->dir_key); free(h->dir_val); free(h->dir_used);
    h->dir_key = NULL; h->dir_val = NULL; h->dir_used = NULL;
    h->dir_cap = h->dir_n = 0;
}

tl_cha_t *tl_host_cha(tl_host_t *h, tl_sock_t s, int id)
{
    if (s >= TL_SOCK_N || id < 0 || id >= h->n_cha[s]) return NULL;
    return &h->cha[s][id];
}

tl_imc_t *tl_host_imc(tl_host_t *h, tl_sock_t s, int id)
{
    if (s >= TL_SOCK_N || id < 0 || id >= h->n_imc[s]) return NULL;
    return &h->imc[s][id];
}

tl_fifo_t *tl_cha_fifo(tl_cha_t *c, const char *queue_group)
{
    for (int i = 0; i < c->n_fifo; i++)
        if (!strcmp(c->fifo_group[i], queue_group)) return &c->fifo[i];
    return NULL;
}

tl_fifo_t *tl_imc_fifo(tl_imc_t *m, const char *module_id)
{
    if (!strcmp(module_id, "imc_write")) return m->shared ? &m->rd : &m->wr;
    return &m->rd;
}

/* ---------------------------------------------------------------- time */

static void cha_advance(tl_cha_t *c, tl_tick_t now)
{
    if (now > c->last_t) {
        unsigned __int128 dt = (unsigned __int128)(now - c->last_t);
        c->sfs.area_live     += (unsigned __int128)c->sfs.live * dt;
        c->sfs.area_reserved += (unsigned __int128)c->sfs.reserved * dt;
        for (int k = 0; k < TL_TORCLASS_N; k++)
            c->tor[k].area += (unsigned __int128)c->tor[k].live * dt;
        c->last_t = now;
    }
    for (int f = 0; f < c->n_fifo; f++) tl_fifo_advance(&c->fifo[f], now);
}

void tl_host_advance(tl_host_t *h, tl_tick_t now)
{
    if (now < h->last_t) return;
    h->last_t = now;
    for (int s = 0; s < TL_SOCK_N; s++) {
        for (int i = 0; i < h->n_cha[s]; i++) cha_advance(&h->cha[s][i], now);
        for (int i = 0; i < h->n_imc[s]; i++) {
            tl_fifo_advance(&h->imc[s][i].rd, now);
            if (!h->imc[s][i].shared) tl_fifo_advance(&h->imc[s][i].wr, now);
            h->imc[s][i].last_t = now;
        }
    }
}

/* ---------------------------------------------------------------- SF */

uint32_t tl_sf_set_of(const tl_cha_t *c, uint64_t line)
{
    return (uint32_t)((line >> 6) % c->sf_sets);
}

static tl_sf_way_t *sf_set(tl_cha_t *c, uint64_t line)
{
    return &c->sf[(size_t)tl_sf_set_of(c, line) * c->sf_ways];
}

static void sf_touch(tl_cha_t *c, tl_sf_way_t *w) { w->stamp = c->stamp_clock++; }

/* ds s3.2.1: live + reserved may never exceed the ways of ONE set.  Checked
 * per set, not per CHA -- a whole-CHA bound would pass while a single set was
 * over-subscribed, which is the failure this invariant exists to catch. */
static void sf_check_set(const tl_cha_t *c, const tl_sf_way_t *set)
{
    uint32_t live = 0, res = 0;
    for (uint32_t w = 0; w < c->sf_ways; w++) {
        if (set[w].valid) live++;
        else if (set[w].reserved) res++;
        /* The occupancy bound is true by construction -- one way holds at most
         * one entry -- so the invariant that can actually FAIL is uniqueness:
         * two ways of one set holding the same line make tl_sf_remove
         * ambiguous, which is how a reserver gets stranded. */
        for (uint32_t v = w + 1; v < c->sf_ways; v++)
            assert(!(set[w].valid && set[v].valid && set[w].line == set[v].line));
    }
    assert(live + res <= c->sf_ways);
    (void)live; (void)res;
}

int tl_sf_set_duplicate(const tl_cha_t *c, uint32_t set_idx)
{
    const tl_sf_way_t *set = &c->sf[(size_t)set_idx * c->sf_ways];
    for (uint32_t w = 0; w < c->sf_ways; w++)
        for (uint32_t v = w + 1; v < c->sf_ways; v++)
            if (set[w].valid && set[v].valid && set[w].line == set[v].line) return 1;
    return 0;
}

uint32_t tl_sf_set_live(const tl_cha_t *c, uint32_t set_idx)
{
    const tl_sf_way_t *set = &c->sf[(size_t)set_idx * c->sf_ways];
    uint32_t n = 0;
    for (uint32_t w = 0; w < c->sf_ways; w++)
        if (set[w].valid || set[w].reserved) n++;
    return n;
}

static void sf_note_peaks(tl_cha_t *c)
{
    if (c->sfs.live > c->sfs.peak_live) c->sfs.peak_live = c->sfs.live;
    if (c->sfs.reserved > c->sfs.peak_reserved) c->sfs.peak_reserved = c->sfs.reserved;
    if (c->sf_pending_live > c->sfs.pending_peak) c->sfs.pending_peak = c->sf_pending_live;
}

tl_sfa_rc_t tl_sf_alloc(tl_cha_t *c, uint64_t line, tl_sfstate_t st, uint64_t txn_id,
                        tl_tick_t now, uint64_t *victim_line)
{
    cha_advance(c, now);
    tl_sf_way_t *set = sf_set(c, line);
    *victim_line = 0;

    /* (1) a way already reserved for THIS transaction */
    for (uint32_t w = 0; w < c->sf_ways; w++)
        if (!set[w].valid && set[w].reserved && set[w].reserved_for == txn_id) {
            set[w] = (tl_sf_way_t){ .valid = 1, .line = line, .state = st };
            sf_touch(c, &set[w]);
            c->sfs.live++; c->sfs.reserved--; c->sfs.inserts++;
            sf_note_peaks(c);
            sf_check_set(c, set);
            return TL_SFA_OK;
        }
    /* An outstanding reservation of MINE whose recall has not finished yet.
     * The requester waits for that ack (ds s3.2.1) instead of taking some
     * other way -- taking another one would orphan this reservation, and a
     * set with every way orphaned can never be allocated from again.  No
     * pending-queue entry: the recall's tl_sf_remove wakes the reserver. */
    for (uint32_t w = 0; w < c->sf_ways; w++)
        if (set[w].valid && set[w].evicting && set[w].reserved && set[w].reserved_for == txn_id)
            return TL_SFA_WAIT;
    /* The line IS tracked, but its way is being recalled for someone else.
     * Installing a second entry for the same line in the same set corrupts
     * the set: tl_sf_remove matches on the line alone, so the recall's ack
     * could free the NEW entry, return reserved_for = 0, and strand the
     * transaction that reserved the way.  Wait for the recall; sf_kick wakes
     * this one once the removal frees something. */
    for (uint32_t w = 0; w < c->sf_ways; w++)
        if (set[w].valid && set[w].evicting && set[w].line == line) {
            idq_push(&c->sf_pending[tl_sf_set_of(c, line)], txn_id);
            c->sf_pending_live++;
            c->sfs.way_waits++;
            sf_note_peaks(c);
            return TL_SFA_WAIT;
        }
    /* the line may already be tracked -- an upgrade re-uses its way */
    for (uint32_t w = 0; w < c->sf_ways; w++)
        if (set[w].valid && !set[w].evicting && set[w].line == line) {
            set[w].state = st;
            sf_touch(c, &set[w]);
            c->sfs.updates++;
            return TL_SFA_OK;
        }
    /* (2) a free, unreserved way */
    for (uint32_t w = 0; w < c->sf_ways; w++)
        if (!set[w].valid && !set[w].reserved) {
            set[w] = (tl_sf_way_t){ .valid = 1, .line = line, .state = st };
            sf_touch(c, &set[w]);
            c->sfs.live++; c->sfs.inserts++;
            sf_note_peaks(c);
            sf_check_set(c, set);
            return TL_SFA_OK;
        }
    /* (3) a victim among the ways that are neither evicting nor reserved */
    {
        int cand[64]; uint32_t n_cand = 0;
        for (uint32_t w = 0; w < c->sf_ways && n_cand < 64; w++)
            if (set[w].valid && !set[w].evicting && !set[w].reserved) cand[n_cand++] = (int)w;
        if (n_cand) {
            uint32_t pick = 0;
            if (c->sf_policy == 0) {                    /* LRU, the main line (D14) */
                for (uint32_t k = 1; k < n_cand; k++)
                    if (set[cand[k]].stamp < set[cand[pick]].stamp) pick = k;
            } else {                                    /* random, the sensitivity arm */
                pick = (uint32_t)(xorshift64(&c->sf_rng) % n_cand);
            }
            tl_sf_way_t *w = &set[cand[pick]];
            w->evicting = 1; w->reserved = 1; w->reserved_for = txn_id;
            c->sfs.evictions_started++;
            *victim_line = w->line;
            sf_check_set(c, set);
            return TL_SFA_RECALL;
        }
    }
    /* (4) every way is locked: park in this set's FIFO */
    idq_push(&c->sf_pending[tl_sf_set_of(c, line)], txn_id);
    c->sf_pending_live++;
    c->sfs.way_waits++;
    sf_note_peaks(c);
    return TL_SFA_WAIT;
}

int tl_sf_lookup(tl_cha_t *c, uint64_t line, tl_sfstate_t *st)
{
    tl_sf_way_t *set = sf_set(c, line);
    c->sfs.lookups++;
    for (uint32_t w = 0; w < c->sf_ways; w++)
        if (set[w].valid && set[w].line == line) {
            if (st) *st = set[w].state;
            sf_touch(c, &set[w]);
            return 1;
        }
    if (st) *st = TL_SF_NONE;
    return 0;
}

int tl_sf_update(tl_cha_t *c, uint64_t line, tl_sfstate_t st)
{
    tl_sf_way_t *set = sf_set(c, line);
    for (uint32_t w = 0; w < c->sf_ways; w++)
        if (set[w].valid && set[w].line == line) {
            set[w].state = st;
            sf_touch(c, &set[w]);
            c->sfs.updates++;
            return 1;
        }
    return 0;
}

uint64_t tl_sf_remove(tl_cha_t *c, uint64_t line, tl_tick_t now)
{
    cha_advance(c, now);
    tl_sf_way_t *set = sf_set(c, line);
    for (uint32_t w = 0; w < c->sf_ways; w++)
        if (set[w].valid && set[w].line == line) {
            uint64_t reserver = set[w].reserved_for;
            set[w].valid = 0; set[w].evicting = 0; set[w].line = 0; set[w].state = TL_SF_NONE;
            c->sfs.live--; c->sfs.removes++;
            if (reserver) { c->sfs.reserved++; set[w].reserved = 1; }
            else            set[w].reserved = 0;
            sf_note_peaks(c);
            return reserver;
        }
    return 0;
}

int tl_sf_release_reservation(tl_cha_t *c, uint64_t line, uint64_t txn_id)
{
    tl_sf_way_t *set = sf_set(c, line);
    int n = 0;
    for (uint32_t w = 0; w < c->sf_ways; w++) {
        if (!set[w].reserved || set[w].reserved_for != txn_id) continue;
        set[w].reserved_for = 0;
        if (!set[w].valid) {                 /* the way was already freed for us */
            set[w].reserved = 0;
            if (c->sfs.reserved) c->sfs.reserved--;
        }
        /* a still-evicting way keeps its lock; its recall will free it with
         * reserved_for = 0, i.e. to whoever is waiting next */
        n++;
    }
    return n;
}

uint64_t tl_sf_pending_pop(tl_cha_t *c, uint64_t line)
{
    uint64_t id = idq_pop(&c->sf_pending[tl_sf_set_of(c, line)]);
    if (id) c->sf_pending_live--;
    return id;
}

/* ---------------------------------------------------------------- LLC */

static tl_llc_way_t *llc_set(tl_cha_t *c, uint64_t line)
{
    return &c->llc[(size_t)((line >> 6) % c->llc_sets) * c->llc_ways];
}

int tl_llc_lookup(tl_cha_t *c, uint64_t line, int *dirty)
{
    tl_llc_way_t *set = llc_set(c, line);
    c->llc_lookups++;
    for (uint32_t w = 0; w < c->llc_ways; w++)
        if (set[w].valid && set[w].line == line) {
            if (dirty) *dirty = set[w].dirty;
            set[w].stamp = c->stamp_clock++;
            c->llc_hits++;
            return 1;
        }
    if (dirty) *dirty = 0;
    return 0;
}

int tl_llc_deposit(tl_cha_t *c, uint64_t line, int dirty, uint64_t *victim_line, int *victim_dirty)
{
    tl_llc_way_t *set = llc_set(c, line);
    c->llc_deposits++;
    if (victim_line) *victim_line = 0;
    if (victim_dirty) *victim_dirty = 0;
    for (uint32_t w = 0; w < c->llc_ways; w++)
        if (set[w].valid && set[w].line == line) {         /* already resident: refresh, no victim */
            set[w].dirty = (uint8_t)(set[w].dirty || dirty);
            set[w].stamp = c->stamp_clock++;
            return 0;
        }
    for (uint32_t w = 0; w < c->llc_ways; w++)
        if (!set[w].valid) {
            set[w] = (tl_llc_way_t){ .valid = 1, .dirty = (uint8_t)!!dirty, .line = line,
                                     .stamp = c->stamp_clock++ };
            c->llc_live++;
            return 0;
        }
    uint32_t pick = 0;
    for (uint32_t w = 1; w < c->llc_ways; w++)
        if (set[w].stamp < set[pick].stamp) pick = w;
    if (victim_line)  *victim_line = set[pick].line;
    if (victim_dirty) *victim_dirty = set[pick].dirty;
    if (set[pick].dirty) c->llc_dirty_evictions++;
    set[pick] = (tl_llc_way_t){ .valid = 1, .dirty = (uint8_t)!!dirty, .line = line,
                                .stamp = c->stamp_clock++ };
    return 1;
}

int tl_llc_remove(tl_cha_t *c, uint64_t line)
{
    tl_llc_way_t *set = llc_set(c, line);
    for (uint32_t w = 0; w < c->llc_ways; w++)
        if (set[w].valid && set[w].line == line) {
            set[w].valid = 0; set[w].dirty = 0; set[w].line = 0;
            c->llc_live--; c->llc_removes++;
            return 1;
        }
    return 0;
}

/* ---------------------------------------------------------------- directory */

static uint64_t dir_hash(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static int dir_grow(tl_host_t *h)
{
    size_t nc = h->dir_cap ? h->dir_cap * 2 : 1024;
    uint64_t *nk = (uint64_t *)calloc(nc, sizeof *nk);
    uint8_t  *nv = (uint8_t *)calloc(nc, sizeof *nv);
    uint8_t  *nu = (uint8_t *)calloc(nc, sizeof *nu);
    if (!nk || !nv || !nu) { free(nk); free(nv); free(nu); return -1; }
    for (size_t i = 0; i < h->dir_cap; i++) {
        if (!h->dir_used[i]) continue;
        size_t j = (size_t)(dir_hash(h->dir_key[i]) & (nc - 1));
        while (nu[j]) j = (j + 1) & (nc - 1);
        nk[j] = h->dir_key[i]; nv[j] = h->dir_val[i]; nu[j] = 1;
    }
    free(h->dir_key); free(h->dir_val); free(h->dir_used);
    h->dir_key = nk; h->dir_val = nv; h->dir_used = nu; h->dir_cap = nc;
    return 0;
}

tl_dirstate_t tl_dir_get(tl_host_t *h, uint64_t line)
{
    if (!h->dir_cap) return TL_DIR_I;
    size_t j = (size_t)(dir_hash(line) & (h->dir_cap - 1));
    while (h->dir_used[j]) {
        if (h->dir_key[j] == line) return (tl_dirstate_t)h->dir_val[j];
        j = (j + 1) & (h->dir_cap - 1);
    }
    return TL_DIR_I;
}

void tl_dir_set(tl_host_t *h, uint64_t line, tl_dirstate_t st)
{
    h->dir_updates++;
    if (h->dir_n * 2 >= h->dir_cap && dir_grow(h)) {
        fprintf(stderr, "tl_host: out of memory growing the directory\n");
        abort();
    }
    size_t j = (size_t)(dir_hash(line) & (h->dir_cap - 1));
    while (h->dir_used[j]) {
        if (h->dir_key[j] == line) { h->dir_val[j] = (uint8_t)st; return; }
        j = (j + 1) & (h->dir_cap - 1);
    }
    h->dir_used[j] = 1; h->dir_key[j] = line; h->dir_val[j] = (uint8_t)st;
    h->dir_n++;
}

/* ---------------------------------------------------------------- TOR */

void tl_tor_alloc(tl_cha_t *c, tl_torclass_t k, tl_tick_t now)
{
    cha_advance(c, now);
    c->tor[k].live++;
    c->tor[k].allocs++;
    if (c->tor[k].live > c->tor[k].peak) c->tor[k].peak = c->tor[k].live;
}

void tl_tor_free(tl_cha_t *c, tl_torclass_t k, tl_tick_t alloc_tick, tl_tick_t now)
{
    cha_advance(c, now);
    if (c->tor[k].live) c->tor[k].live--;
    c->tor[k].frees++;
    tl_tick_t res = now >= alloc_tick ? now - alloc_tick : 0;
    c->tor[k].sum_residency += res;
    c->tor[k].res_hist[tl_res_bin(res)]++;
}
