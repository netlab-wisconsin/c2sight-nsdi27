/* tl_engine.c — the event loop of ds s2.1 / s3.5 / s3.7 / s5.2.
 *
 * Shape of one run:
 *   ISSUE   an EV_ISSUE fires at every scheduled access tick, whether or not
 *           anything has completed.  The request source never waits: that is
 *           what makes device_issue_rate an INPUT rather than something the
 *           model's own latency decides (ds s2.1).
 *   walk    each access becomes zero, one or more transactions; a transaction
 *           walks its flow's node list, forking and joining, one heap event
 *           per node completion.
 *   DRAIN   issue stops, the heap runs dry, and the second window closes.
 *
 * Three rules are load-bearing and easy to get wrong, so they are named here:
 *
 *  1. A TOR entry is allocated at the ingress module's DEQUEUE tick, not at
 *     its arrival (ds s3.8), so the wait in front of the ingress port is
 *     `ingress_wait` and not residency.  That is a separate EV_TOR event
 *     rather than an inline call, because every occupancy integral must be
 *     advanced monotonically in event order.
 *  2. A parked branch RE-RUNS its whole node when it wakes.  An SF insert that
 *     had to wait for a recall pays the SF pipe again; it does not teleport.
 *  3. A late fill never revives a replaced tag.  The logical cache owns that
 *     rule through generation ids (tl_dcache); the engine only reports it.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tl_engine.h"
#include "tl_policy.h"

enum { EV_ISSUE = 1, EV_NODE_DONE, EV_FILL_READY, EV_ISSUE_END, EV_TOR, EV_START_TXN };

/* --------------------------------------------------------------- u64 map */

typedef struct { uint64_t *k; uint64_t *v; uint8_t *used; size_t cap, n; } map_t;

static uint64_t mix64(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static void map_free(map_t *m) { free(m->k); free(m->v); free(m->used); memset(m, 0, sizeof *m); }

static void map_put(map_t *m, uint64_t k, uint64_t v);

static void map_grow(map_t *m)
{
    map_t nm = { 0 };
    nm.cap = m->cap ? m->cap * 2 : 256;
    nm.k = (uint64_t *)calloc(nm.cap, sizeof *nm.k);
    nm.v = (uint64_t *)calloc(nm.cap, sizeof *nm.v);
    nm.used = (uint8_t *)calloc(nm.cap, sizeof *nm.used);
    if (!nm.k || !nm.v || !nm.used) { fprintf(stderr, "tl_engine: out of memory\n"); abort(); }
    for (size_t i = 0; i < m->cap; i++) if (m->used[i]) map_put(&nm, m->k[i], m->v[i]);
    map_free(m);
    *m = nm;
}

static void map_put(map_t *m, uint64_t k, uint64_t v)
{
    if (m->n * 2 >= m->cap) map_grow(m);
    size_t j = (size_t)(mix64(k) & (m->cap - 1));
    while (m->used[j]) {
        if (m->k[j] == k) { m->v[j] = v; return; }
        j = (j + 1) & (m->cap - 1);
    }
    m->used[j] = 1; m->k[j] = k; m->v[j] = v; m->n++;
}

static int map_get(const map_t *m, uint64_t k, uint64_t *v)
{
    if (!m->cap) return 0;
    size_t j = (size_t)(mix64(k) & (m->cap - 1));
    while (m->used[j]) {
        if (m->k[j] == k) { if (v) *v = m->v[j]; return 1; }
        j = (j + 1) & (m->cap - 1);
    }
    return 0;
}

/* Backward-shift deletion keeps the probe chains intact. */
static void map_del(map_t *m, uint64_t k)
{
    if (!m->cap) return;
    size_t j = (size_t)(mix64(k) & (m->cap - 1));
    while (m->used[j]) {
        if (m->k[j] == k) break;
        j = (j + 1) & (m->cap - 1);
    }
    if (!m->used[j]) return;
    m->used[j] = 0; m->n--;
    size_t i = j;
    for (;;) {
        i = (i + 1) & (m->cap - 1);
        if (!m->used[i]) break;
        uint64_t kk = m->k[i], vv = m->v[i];
        m->used[i] = 0; m->n--;
        map_put(m, kk, vv);
    }
}

/* --------------------------------------------------------------- objects */

typedef struct tl_txn tl_txn_t;
typedef struct { tl_txn_t *txn; int node; tl_fifo_t *fifo; } tl_branch_t;

struct tl_txn {
    uint64_t id;
    const tl_flow_t *flow;
    tl_opcode_t opcode;
    uint64_t line;
    tl_sock_t home;
    int cha_req, cha_home, cha_other, imc_home;
    int has_access; uint64_t access_seq; uint32_t sub_seq;
    tl_line_access_t la;                    /* valid when has_access */
    uint64_t gen;                           /* the device generation this txn serves (0 = none) */
    tl_tick_t t_ready;
    tl_tick_t tor_alloc[TL_TORCLASS_N];
    tl_sock_t ipq_sock; int ipq_cha;
    uint8_t join_arrived[8];
    int branches_live;
    uint32_t done_flags;
    int completed_access;
    int alloc, upgrade, full_line, dirty_data, is_evict, on_line_chain;
    int sf_removed;                         /* this transaction has already run its A_SF_REMOVE */
    const char *how;                        /* "miss" | "pending_hit": how the access got here */
    tl_dstate_t alloc_state, final_state;
    tl_branch_t *park_br; int park_node;
    uint64_t next_same_line;
    int started;
};

typedef struct pend {
    tl_line_access_t la;
    tl_tick_t t_issue;
    struct pend *next;
} pend_t;

/* One entry of the per-generation recall wait list. */
typedef struct tl_wait { uint64_t txn_id; struct tl_wait *next; } tl_wait_t;

struct tl_engine {
    tl_cfg_t cfg;
    const tl_profile_t *prof;
    tl_addr_map_t *addr;
    tl_stats_t *st;
    tl_host_t host;
    tl_dcache_t *dc;
    tl_predictor_t pred; int have_pred;
    tl_heap_t *heap;

    uint64_t next_txn_id;
    map_t txns;          /* txn id  -> tl_txn_t*        */
    map_t line_tail;     /* line    -> txn id           */
    map_t evict_line;    /* line    -> in-flight device eviction txn id */
    map_t gen_recall;    /* gen     -> LIST of recall txns parked on A_DEV_INVALIDATE */
    map_t gen_txn;       /* gen     -> the fill transaction that will grant it */
    map_t pend_map;      /* gen     -> pend_t* list head */
    map_t acc_left;      /* access_seq -> sub-accesses not yet complete */
    uint64_t txns_live, peak_txns;

    uint64_t issued, completed_txn_accesses, line_accesses;
    tl_tick_t t0, t_issue_end, t_drain_end, now;
    int incomplete, fatal;
    char fatal_msg[192];
    uint64_t causality_violations, unknown_latency_hits;
    tl_tick_t first_txn_tick[TL_OPC_N];

    tl_trace_src_t *src; tl_line_access_t la_buf; int la_valid;
    uint64_t n_access_total, n_instr_total;
    FILE *ev_csv; uint64_t ev_seen;
};

/* --------------------------------------------------------------- helpers */

static void fatal(tl_engine_t *e, const char *fmt, ...)
{
    if (e->fatal) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(e->fatal_msg, sizeof e->fatal_msg, fmt, ap);
    va_end(ap);
    e->fatal = 1;
    fprintf(stderr, "tl_engine: %s\n", e->fatal_msg);
}

static tl_sock_t other_sock(tl_sock_t s) { return s == TL_SOCK_LS ? TL_SOCK_RS : TL_SOCK_LS; }

static tl_sock_t where_sock(const tl_txn_t *t, uint8_t w)
{
    switch (w) {
    case TL_W_HOME_CHA: case TL_W_HOME_IMC: return t->home;
    case TL_W_OTHER_CHA:                    return other_sock(t->home);
    default:                                return TL_SOCK_LS;
    }
}

static tl_cha_t *where_cha(tl_engine_t *e, tl_txn_t *t, uint8_t w)
{
    switch (w) {
    case TL_W_HOME_CHA:  return tl_host_cha(&e->host, t->home, t->cha_home);
    case TL_W_OTHER_CHA: return tl_host_cha(&e->host, other_sock(t->home), t->cha_other);
    default:             return tl_host_cha(&e->host, TL_SOCK_LS, t->cha_req);
    }
}

static tl_txn_t *txn_of(tl_engine_t *e, uint64_t id)
{
    uint64_t p = 0;
    if (!id || !map_get(&e->txns, id, &p)) return NULL;
    return (tl_txn_t *)(uintptr_t)p;
}

static void ev_sample(tl_engine_t *e, const tl_txn_t *t, int node, const char *what, tl_tick_t tick)
{
    if (!e->ev_csv || !e->cfg.events_sample) return;
    if (e->ev_seen++ % e->cfg.events_sample) return;
    fprintf(e->ev_csv, "%llu,%llu,%s,%d,%s,%llu\n",
            (unsigned long long)tick, (unsigned long long)t->id,
            t->flow ? t->flow->flow_id : "-", node, what, (unsigned long long)t->line);
}

/* --------------------------------------------------------------- txn life */

static void start_txn(tl_engine_t *e, tl_txn_t *t, tl_tick_t now);
static void advance_branch(tl_engine_t *e, tl_branch_t *br, int next, tl_tick_t now);
static void spawn_eviction(tl_engine_t *e, uint64_t line, tl_dstate_t state, uint64_t gen, tl_tick_t now);

static tl_txn_t *new_txn(tl_engine_t *e, tl_opcode_t opc, uint64_t line, int full_line, tl_tick_t now)
{
    uint64_t sim_pa = tl_addr_sim_pa(e->addr, line);
    if (sim_pa == UINT64_MAX) { fatal(e, "page map exhausted at line 0x%llx", (unsigned long long)line); return NULL; }
    tl_txn_t *t = (tl_txn_t *)calloc(1, sizeof *t);
    if (!t) { fatal(e, "out of memory"); return NULL; }
    t->id = ++e->next_txn_id;
    t->opcode = opc;
    t->line = line;
    t->home = e->cfg.home;
    t->full_line = full_line;
    t->cha_req  = tl_addr_cha(e->addr, TL_SOCK_LS, sim_pa);
    t->cha_home = tl_addr_cha(e->addr, t->home, sim_pa);
    t->cha_other = tl_addr_cha(e->addr, other_sock(t->home), sim_pa);
    t->imc_home = tl_addr_imc(e->addr, t->home, sim_pa);
    if (t->cha_req < 0 || t->cha_home < 0 || t->cha_other < 0 || t->imc_home < 0) {
        fatal(e, "address map cannot place sim PA 0x%llx (outside its verified range)",
              (unsigned long long)sim_pa);
        free(t);
        return NULL;
    }
    /* The flow is chosen against the host state visible at transaction
     * creation, one link crossing before the request actually reaches the
     * ingress.  Marked `assumed` in the run's flows.json. */
    int llc_hit = 0;
    {
        /* Look in BOTH LLCs.  An evicted or pushed device line lands in the
         * DEVICE socket's LLC whatever the home is (device_evict_destination
         * s2 / s5), so a far-homed line can be resident on LS while its home
         * is RS -- checking only the home's LLC made every `_far_llchit` flow
         * unreachable and charged those re-reads a directory and a DRAM read.
         * A peek, not a counted lookup: the counted one is the flow's own
         * A_LLC_LOOKUP node, so undo what tl_llc_lookup counted. */
        tl_cha_t *cs[2] = { tl_host_cha(&e->host, t->home, t->cha_home),
                            tl_host_cha(&e->host, TL_SOCK_LS, t->cha_req) };
        for (int k = 0; k < 2; k++) {
            if (!cs[k] || (k && cs[1] == cs[0])) continue;
            int d, h2 = tl_llc_lookup(cs[k], line, &d);
            cs[k]->llc_lookups--; if (h2) { cs[k]->llc_hits--; llc_hit = 1; }
        }
    }
    t->flow = tl_flow_match(opc, full_line, t->home, llc_hit);
    if (!t->flow) {
        fatal(e, "no flow for opcode %s full_line=%d home=%s llc_hit=%d",
              tl_opcode_name[opc], full_line, tl_sock_name[t->home], llc_hit);
        free(t); return NULL;
    }
    t->t_ready = now;
    map_put(&e->txns, t->id, (uint64_t)(uintptr_t)t);
    e->txns_live++;
    if (e->txns_live > e->peak_txns) e->peak_txns = e->txns_live;
    if (e->first_txn_tick[opc] == UINT64_MAX) e->first_txn_tick[opc] = now;
    {
        char m[48];
        snprintf(m, sizeof m, "txn_%s", tl_opcode_name[opc]);
        tl_stats_inc(e->st, m, TL_SOCK_N, -1, NULL, 1);
    }
    return t;
}

/* ds s3.5: conflicting transactions on ONE line are serialised in trace
 * order; independent lines overlap freely. */
static void enqueue_on_line(tl_engine_t *e, tl_txn_t *t, tl_tick_t now)
{
    uint64_t tail_id = 0;
    if (map_get(&e->line_tail, t->line, &tail_id)) {
        tl_txn_t *tail = txn_of(e, tail_id);
        if (tail) {
            tail->next_same_line = t->id;
            map_put(&e->line_tail, t->line, t->id);
            t->on_line_chain = 1;
            return;                       /* parked: the predecessor starts it */
        }
    }
    map_put(&e->line_tail, t->line, t->id);
    t->on_line_chain = 1;
    start_txn(e, t, now);
}

static void retire_txn(tl_engine_t *e, tl_txn_t *t, tl_tick_t now)
{
    if (t->is_evict) map_del(&e->evict_line, t->line);
    if (t->on_line_chain) {
        uint64_t tail_id = 0;
        if (map_get(&e->line_tail, t->line, &tail_id) && tail_id == t->id)
            map_del(&e->line_tail, t->line);
        if (t->next_same_line) {
            tl_txn_t *nx = txn_of(e, t->next_same_line);
            if (nx && !nx->started) start_txn(e, nx, now);
        }
    }
    if (t->alloc && t->gen) map_del(&e->gen_txn, t->gen);
    /* An eviction or a recall owns the generation it was carrying. */
    if (t->gen && (t->is_evict || t->opcode == TL_OPC_SF_RECALL))
        tl_dcache_gen_release(e->dc, t->gen);
    map_del(&e->txns, t->id);
    e->txns_live--;
    free(t);
}

static void retire_branch(tl_engine_t *e, tl_branch_t *br, tl_tick_t now)
{
    tl_txn_t *t = br->txn;
    free(br);
    if (--t->branches_live == 0) retire_txn(e, t, now);
}

/* --------------------------------------------------------------- actions */

static const char *imc_read_cause(const tl_flow_t *f)
{
    for (int i = 0; i < f->n_nodes; i++)
        if (f->nodes[i].actions & A_DIR_LOOKUP) return "shared";
    return "rmw";
}

static void access_sub_done(tl_engine_t *e, const tl_line_access_t *la, tl_tick_t now, const char *how);

static void do_completion(tl_engine_t *e, tl_txn_t *t, tl_tick_t now)
{
    if (!t->has_access || t->completed_access) return;
    t->completed_access = 1;
    access_sub_done(e, &t->la, now, t->how ? t->how : "miss");
}


/* ds s3.2.1: "the implementation must let the events that free a resource make
 * progress -- no artificial deadlock".  A way handed straight to its reserver
 * frees nothing for the transactions parked on that set, so waking them only
 * on an unreserved free wedges every full set.  Wake one parked allocation
 * whenever the set can make progress at all: a free unreserved way, or a way
 * that is still a legal recall victim. */
static int sf_set_can_progress(const tl_cha_t *c, uint64_t line)
{
    const tl_sf_way_t *set = &c->sf[(size_t)tl_sf_set_of(c, line) * c->sf_ways];
    for (uint32_t w = 0; w < c->sf_ways; w++) {
        if (!set[w].valid && !set[w].reserved) return 1;
        if (set[w].valid && !set[w].evicting && !set[w].reserved) return 1;
    }
    return 0;
}

static void sf_kick(tl_engine_t *e, tl_cha_t *c, uint64_t line, tl_tick_t now)
{
    if (!sf_set_can_progress(c, line)) return;
    /* Drain the queue: each woken allocation re-runs its node (rule 2), which
     * schedules a FUTURE event, so this loop cannot re-enter itself. */
    for (;;) {
        uint64_t id = tl_sf_pending_pop(c, line);
        if (!id) return;
        tl_txn_t *r = txn_of(e, id);
        if (!r || !r->park_br) continue;                 /* a stale queue entry */
        tl_branch_t *b = r->park_br; int nd = r->park_node;
        r->park_br = NULL;
        advance_branch(e, b, nd, now);
    }
}

/* A recall parked on a generation whose fill has since parked itself would
 * wait forever, so the moment a fill parks we release the recall.  Together
 * with the check inside A_DEV_INVALIDATE this covers both orders. */
static void gen_recall_push(tl_engine_t *e, uint64_t gen, uint64_t txn_id)
{
    tl_wait_t *w = (tl_wait_t *)calloc(1, sizeof *w);
    if (!w) { fatal(e, "out of memory"); return; }
    w->txn_id = txn_id;
    uint64_t head = 0;
    map_get(&e->gen_recall, gen, &head);
    w->next = (tl_wait_t *)(uintptr_t)head;
    map_put(&e->gen_recall, gen, (uint64_t)(uintptr_t)w);
}

/* Wake EVERY recall parked on @gen.  A single-slot map silently dropped the
 * first of two recalls on one generation, and the SF way it was created to
 * free was then never released. */
static void release_recall_on_gen(tl_engine_t *e, uint64_t gen, tl_tick_t now)
{
    uint64_t head = 0;
    if (!gen || !map_get(&e->gen_recall, gen, &head)) return;
    map_del(&e->gen_recall, gen);
    tl_wait_t *w = (tl_wait_t *)(uintptr_t)head;
    while (w) {
        tl_wait_t *nx = w->next;
        tl_txn_t *r = txn_of(e, w->txn_id);
        if (r && r->park_br) {
            tl_branch_t *b = r->park_br; int nd = r->park_node;
            r->park_br = NULL;
            advance_branch(e, b, nd, now);
        }
        free(w);
        w = nx;
    }
}

/* Returns 1 when the branch parked and must not advance. */
static int exec_actions(tl_engine_t *e, tl_branch_t *br, const tl_node_t *n, tl_tick_t now)
{
    tl_txn_t *t = br->txn;
    uint32_t a = n->actions;
    tl_cha_t *cha = where_cha(e, t, n->where);
    tl_sock_t sk = where_sock(t, n->where);

    if (a & A_SF_LOOKUP) { tl_sfstate_t s; tl_sf_lookup(cha, t->line, &s); }
    if (a & A_LLC_LOOKUP) { int d; tl_llc_lookup(cha, t->line, &d); }
    if (a & A_RSF_LOOKUP) cha->rsf_lookups++;
    if (a & A_RSF_INSERT) cha->rsf_inserts++;
    if (a & A_RSF_REMOVE) cha->rsf_removes++;
    if (a & A_DIR_LOOKUP) {
        (void)tl_dir_get(&e->host, t->line);
        tl_stats_inc(e->st, "dir_lookup", sk, cha->id, "shared", 1);
    }
    if (a & A_IMC_READ) {
        tl_stats_inc(e->st, "imc_read", sk, t->imc_home, imc_read_cause(t->flow), 1);
        tl_stats_inc(e->st, "imc_bytes_read", sk, t->imc_home, NULL, TL_LINE_BYTES);
    }
    if (a & A_IMC_WRITE) {
        tl_stats_inc(e->st, "imc_write", sk, t->imc_home, (a & A_DIR_UPDATE) ? "shared" : "data", 1);
        tl_stats_inc(e->st, "imc_bytes_written", sk, t->imc_home, NULL, TL_LINE_BYTES);
    }
    if (a & A_DIR_UPDATE) tl_dir_set(&e->host, t->line, TL_DIR_I);

    /* --- the two actions that can park the branch --- */
    if (a & (A_SF_INSERT | A_SF_INSERT_OR_UPDATE)) {
        /* ds s3.5: a generation id exists so a superseded transaction cannot
         * establish or release tracking that belongs to a later one.  If the
         * device tag this fill was for is gone, or now belongs to a newer
         * generation, the host must NOT be told the device holds the line. */
        tl_dc_hit_t own;
        if (t->gen && (!tl_dcache_peek(e->dc, t->line, &own) || own.gen != t->gen)) {
            /* Give the way back before leaving: a reservation this transaction
             * will never claim locks that way for the rest of the run. */
            if (tl_sf_release_reservation(cha, t->line, t->id)) sf_kick(e, cha, t->line, now);
            goto sf_insert_done;
        }
        tl_sfstate_t want = (t->alloc_state == TL_DST_S) ? TL_SF_S : TL_SF_EM;
        if (t->upgrade) want = TL_SF_EM;
        uint64_t victim = 0;
        tl_sfa_rc_t rc = tl_sf_alloc(cha, t->line, want, t->id, now, &victim);
        if (rc == TL_SFA_RECALL) {
            /* Skip the recall only when the device's own eviction of this line
             * still has its SF removal ahead of it.  An eviction that already
             * removed the entry cannot free the way a SECOND time -- if the
             * line was re-tracked since, the way would stay locked forever. */
            uint64_t in_flight = 0;
            tl_txn_t *ev = map_get(&e->evict_line, victim, &in_flight) ? txn_of(e, in_flight) : NULL;
            /* ... and only when that eviction has actually STARTED.  One still
             * queued behind a fill of the same line cannot free anything: the
             * fill it is behind may be parked on this very SF set. */
            if (!ev || ev->sf_removed || !ev->started) {
                tl_dc_hit_t vh; uint64_t vgen = 0;
                if (tl_dcache_lookup(e->dc, victim, &vh)) vgen = vh.gen;
                tl_txn_t *r = new_txn(e, TL_OPC_SF_RECALL, victim, 1, now);
                if (!r) return 1;
                r->gen = vgen;
                /* A recall is HOST-initiated and deliberately bypasses the
                 * per-line serialisation of ds s3.5, which orders the DEVICE's
                 * own conflicting requests.  Queueing it behind a device
                 * transaction that is itself parked on this very SF set is a
                 * circular wait, and ds s3.2.1 forbids exactly that. */
                start_txn(e, r, now);
            }
            t->park_br = br; t->park_node = br->node;
            release_recall_on_gen(e, t->gen, now);
            return 1;
        }
        if (rc == TL_SFA_WAIT) {
            t->park_br = br; t->park_node = br->node;
            release_recall_on_gen(e, t->gen, now);
            return 1;
        }
        /* the allocation consumed a reservation or a free way: whatever else
         * this set can now do, let one parked allocation try it */
        sf_kick(e, cha, t->line, now);
    }
sf_insert_done:
    if (a & A_SF_UPDATE) tl_sf_update(cha, t->line, TL_SF_EM);
    if (a & A_DEV_INVALIDATE) {
        tl_gen_t *g = t->gen ? tl_dcache_gen(e->dc, t->gen) : NULL;
        if (g && g->phase == TL_GEN_FILLING) {
            /* ds s3.5: wait for the fill the device already accepted -- UNLESS
             * that fill is itself parked.  A fill parked on an SF way can only
             * be released by a recall, so waiting for it here is the circular
             * wait ds s3.2.1 forbids.  The tag is dropped now instead, and the
             * late fill will find no tag to revive (ds s3.5, generation ids). */
            uint64_t fid = 0;
            tl_txn_t *ft = map_get(&e->gen_txn, t->gen, &fid) ? txn_of(e, fid) : NULL;
            /* A fill still QUEUED on its line chain is as blocked as a parked
             * one: the chain head it waits behind may itself be parked on this
             * very SF way.  Only wait for a fill that is actually running. */
            if (!ft || (ft->started && !ft->park_br)) {
                gen_recall_push(e, t->gen, t->id);
                t->park_br = br; t->park_node = br->node;
                return 1;
            }
        }
        tl_dstate_t st = tl_dcache_invalidate(e->dc, t->line, t->gen);
        if (st != TL_DST_I) {
            tl_stats_inc(e->st, "back_invalidation", TL_SOCK_N, -1, NULL, 1);
            if (st == TL_DST_M) { t->dirty_data = 1; tl_stats_inc(e->st, "dirty_recall", TL_SOCK_N, -1, NULL, 1); }
        }
    }
    if (a & A_SF_REMOVE) {
        /* The mirror of the insert guard: a DEVICE eviction may only remove the
         * tracking its own generation established.  If the device has since
         * re-acquired the line under a newer generation, that generation owns
         * the SF entry.  A host recall is different -- it is removing the entry
         * on the host's own behalf and must always succeed. */
        tl_dc_hit_t own2;
        if (t->is_evict && t->gen && tl_dcache_peek(e->dc, t->line, &own2) && own2.gen != t->gen)
            goto sf_remove_done;
        t->sf_removed = 1;
        uint64_t reserver = tl_sf_remove(cha, t->line, now);
        if (reserver) {
            tl_txn_t *r = txn_of(e, reserver);
            if (r && r->park_br) {
                tl_branch_t *b2 = r->park_br; int nd = r->park_node;
                r->park_br = NULL;
                /* rule 2: the waiter re-runs its whole node, service and all */
                advance_branch(e, b2, nd, now);
            }
        }
        sf_kick(e, cha, t->line, now);
    }
sf_remove_done:
    if (a & A_LLC_DEPOSIT) {
        /* A recall deposits only what the device actually handed back. */
        int carries_data = (t->opcode != TL_OPC_SF_RECALL) || t->dirty_data;
        if (carries_data) {
            int dirty = (t->opcode == TL_OPC_DIRTYEVICT) || (t->opcode == TL_OPC_ITOMWR) || t->dirty_data;
            uint64_t vline = 0; int vdirty = 0;
            if (tl_llc_deposit(cha, t->line, dirty, &vline, &vdirty) && vdirty) {
                /* Same reason as the recall: an LLC victim writeback is host
                 * business and must never wait behind a device transaction. */
                tl_txn_t *wb = new_txn(e, TL_OPC_LLC_WB, vline, 1, now);
                if (wb) start_txn(e, wb, now);
            }
        }
    }
    if (a & A_LLC_REMOVE) tl_llc_remove(cha, t->line);

    for (int k = 0; k < TL_TORCLASS_N; k++) {
        uint32_t bit = (k == TL_TOR_PRQ) ? A_TOR_FREE_REQ : (k == TL_TOR_RRQ) ? A_TOR_FREE_HOME : A_TOR_FREE_IPQ;
        if (!(a & bit)) continue;
        tl_cha_t *c2 = (k == TL_TOR_PRQ) ? tl_host_cha(&e->host, TL_SOCK_LS, t->cha_req)
                     : (k == TL_TOR_RRQ) ? tl_host_cha(&e->host, t->home, t->cha_home)
                                         : tl_host_cha(&e->host, t->ipq_sock, t->ipq_cha);
        tl_tor_free(c2, (tl_torclass_t)k, t->tor_alloc[k], now);
    }

    if (a & (A_DATA_READY | A_PERM_READY | A_DEV_COMPLETE)) {
        t->done_flags |= (a & (A_DATA_READY | A_PERM_READY | A_DEV_COMPLETE));
        if (t->gen && (t->alloc || t->upgrade) && (a & (A_DATA_READY | A_PERM_READY))) {
            if (t->upgrade) {
                tl_dcache_set_state(e->dc, t->gen, t->final_state);
            } else {
                /* Push the ready event even when the tag is already gone: the
                 * data DID reach the device, and an access parked on this fill
                 * has been accepted and may not be cancelled (ds s3.5). */
                int landed = tl_dcache_fill_done(e->dc, t->gen, now);
                (void)landed;
                /* D8, revised 2026-09-08 (tl_smoke block C, cells C8-C10): a
                 * device fill writes the home's in-memory directory when the
                 * home is FAR and the fill takes ownership (E/M) -- an owned
                 * or wr-owned fill turns every later home lookup into
                 * dir_lookup_snp 1.00, a shared fill leaves the floor.  The
                 * near home's directory tracks remote sockets only, and the
                 * device is local to it.  Modes: 0 never, 1 every fill (the
                 * pre-smoke reading of s_r_insights T4), 2 far E/M fills. */
                int dir_write = e->host.dir_update_on_device_fill == 1 ||
                                (e->host.dir_update_on_device_fill == 2 && t->home == TL_SOCK_RS &&
                                 t->final_state != TL_DST_S && t->final_state != TL_DST_I);
                if (dir_write) {
                    tl_dir_set(&e->host, t->line, TL_DIR_A);
                    /* cause `metadata`: only the directory bits change -- the
                     * iMC's own read-modify-write, invisible to the CHA's
                     * IMC_WRITES_COUNT (tl_smoke A9/A10 read 0.05-0.10/op). */
                    tl_stats_inc(e->st, "imc_write", t->home, t->imc_home, "metadata", 1);
                    tl_stats_inc(e->st, "imc_bytes_written", t->home, t->imc_home, NULL, TL_LINE_BYTES);
                }
                if (t->final_state == TL_DST_M) tl_dcache_set_state(e->dc, t->gen, TL_DST_M);
                tl_heap_push(e->heap, now, TL_PRIO_COMPLETE, EV_FILL_READY, NULL, t->gen);
            }
        }
        if (t->is_evict && e->host.dir_clear_on_clean_evict) tl_dir_set(&e->host, t->line, TL_DIR_I);
        do_completion(e, t, now);
    }
    ev_sample(e, t, br->node, "node_done", now);
    return 0;
}

/* --------------------------------------------------------- the node walk */

static void schedule_tor_alloc(tl_engine_t *e, tl_txn_t *t, const tl_node_t *n, tl_tick_t tick)
{
    static const struct { uint32_t bit; int cls; } A[] = {
        { A_TOR_ALLOC_REQ, TL_TOR_PRQ }, { A_TOR_ALLOC_HOME, TL_TOR_RRQ }, { A_TOR_ALLOC_IPQ, TL_TOR_IPQ },
    };
    for (size_t k = 0; k < sizeof A / sizeof A[0]; k++) {
        if (!(n->actions & A[k].bit)) continue;
        if (A[k].cls == TL_TOR_IPQ) { t->ipq_sock = where_sock(t, n->where); t->ipq_cha = where_cha(e, t, n->where)->id; }
        t->tor_alloc[A[k].cls] = tick;
        tl_heap_push(e->heap, tick, TL_PRIO_PORT, EV_TOR, (void *)(uintptr_t)t->id, (uint64_t)A[k].cls);
    }
}

static void schedule_visit(tl_engine_t *e, tl_branch_t *br, int node, tl_tick_t arrival)
{
    tl_txn_t *t = br->txn;
    const tl_node_t *n = &t->flow->nodes[node];
    tl_sock_t sk = where_sock(t, n->where);
    const tl_mod_row_t *row = tl_profile_find(e->prof, n->module_id, n->operation, sk);
    if (!row) {
        fatal(e, "flow %s node %d: no profile row for %s/%s on %s",
              t->flow->flow_id, node, n->module_id, n->operation, tl_sock_name[sk]);
        return;
    }
    tl_tick_t service = row->latency_ticks;
    if (service == TL_LAT_UNKNOWN) {                 /* ds s3.9: unknown is not zero */
        e->unknown_latency_hits++;
        tl_stats_note_unknown_latency(e->st, n->module_id);
        service = 0;
    }
    br->node = node;
    tl_tick_t complete;
    if (row->queued) {
        tl_fifo_t *f = (n->where == TL_W_HOME_IMC)
            ? tl_imc_fifo(tl_host_imc(&e->host, sk, t->imc_home), n->module_id)
            : tl_cha_fifo(where_cha(e, t, n->where), row->queue_group);
        if (!f) { fatal(e, "no FIFO for queue_group '%s' on %s", row->queue_group, n->module_id); return; }
        tl_tick_t enq, deq;
        tl_fifo_admit(f, arrival, service, &enq, &deq, &complete);
        br->fifo = f;
        schedule_tor_alloc(e, t, n, deq);
    } else {
        br->fifo = NULL;
        schedule_tor_alloc(e, t, n, arrival);
        complete = arrival + service;
    }
    tl_heap_push(e->heap, complete, TL_PRIO_COMPLETE, EV_NODE_DONE, br, 0);
}

static void advance_branch(tl_engine_t *e, tl_branch_t *br, int next, tl_tick_t now)
{
    tl_txn_t *t = br->txn;
    while (next >= 0) {
        const tl_node_t *n = &t->flow->nodes[next];
        if (n->kind == TL_N_FORK) {
            tl_branch_t *nb = (tl_branch_t *)calloc(1, sizeof *nb);
            if (!nb) { fatal(e, "out of memory"); return; }
            nb->txn = t;
            t->branches_live++;
            advance_branch(e, nb, n->fork_to, now);
            next = n->next;
            continue;
        }
        if (n->kind == TL_N_JOIN) {
            if (++t->join_arrived[n->join_id] < 2) { retire_branch(e, br, now); return; }
            next = n->next;
            continue;
        }
        schedule_visit(e, br, next, now);
        return;
    }
    retire_branch(e, br, now);
}

static void start_txn(tl_engine_t *e, tl_txn_t *t, tl_tick_t now)
{
    t->started = 1;
    t->branches_live = 1;
    tl_branch_t *br = (tl_branch_t *)calloc(1, sizeof *br);
    if (!br) { fatal(e, "out of memory"); return; }
    br->txn = t;
    if (now < t->t_ready) now = t->t_ready;
    advance_branch(e, br, 0, now);
}

/* ------------------------------------------------------- device eviction */

static void spawn_eviction(tl_engine_t *e, uint64_t line, tl_dstate_t state, uint64_t gen, tl_tick_t now)
{
    /* Whoever does NOT become a transaction still has to let the generation
     * record go, or a run ends with live generations and no tags (gate 4). */
    if (state == TL_DST_I) { if (gen) tl_dcache_gen_release(e->dc, gen); return; }
    uint64_t exist = 0;
    if (map_get(&e->evict_line, line, &exist)) {              /* already being given up */
        if (gen) tl_dcache_gen_release(e->dc, gen);
        return;
    }
    tl_opcode_t opc = (state == TL_DST_M) ? TL_OPC_DIRTYEVICT
                    : (state == TL_DST_E) ? TL_OPC_CLEANEVICT : TL_OPC_CLEANEVICTNODATA;
    tl_txn_t *t = new_txn(e, opc, line, 1, now);
    if (!t) { if (gen) tl_dcache_gen_release(e->dc, gen); return; }
    t->is_evict = 1;
    t->gen = gen;
    t->dirty_data = (state == TL_DST_M);
    map_put(&e->evict_line, line, t->id);
    tl_stats_inc(e->st, (state == TL_DST_M) ? "dirty_evict" : "clean_evict", TL_SOCK_N, -1, NULL, 1);
    enqueue_on_line(e, t, now);
}

/* --------------------------------------------------------------- accesses */

static void access_sub_done(tl_engine_t *e, const tl_line_access_t *la, tl_tick_t now, const char *how)
{
    tl_stats_access_sub_done(e->st, la->access_seq, la->sub_seq, now, how);
    uint64_t left = 0;
    if (map_get(&e->acc_left, la->access_seq, &left)) {
        if (left > 1) map_put(&e->acc_left, la->access_seq, left - 1);
        else {
            map_del(&e->acc_left, la->access_seq);
            tl_stats_inc(e->st, "completed_accesses", TL_SOCK_N, -1, NULL, 1);
        }
    }
}

static void park_pending(tl_engine_t *e, uint64_t gen, const tl_line_access_t *la, tl_tick_t now)
{
    pend_t *p = (pend_t *)calloc(1, sizeof *p);
    if (!p) { fatal(e, "out of memory"); return; }
    p->la = *la; p->t_issue = now;
    uint64_t head = 0;
    map_get(&e->pend_map, gen, &head);
    p->next = (pend_t *)(uintptr_t)head;
    map_put(&e->pend_map, gen, (uint64_t)(uintptr_t)p);
    tl_gen_t *g = tl_dcache_gen(e->dc, gen);
    if (g) g->n_waiters++;
}

static void issue_txn(tl_engine_t *e, const tl_line_access_t *la, const tl_decision_t *d,
                      tl_tick_t now, const char *how)
{
    tl_opcode_t opc = d->opcode;
    /* --nc-push: the full-line non-cacheable write becomes a push into the
     * host LLC.  A partial-line write keeps WOWrInv -- the two must not share
     * a name (ds s3.3). */
    if (e->cfg.nc_push && opc == TL_OPC_WOWRINVF) opc = TL_OPC_ITOMWR;

    if (d->evict_first) {
        tl_dc_hit_t h;
        if (tl_dcache_lookup(e->dc, la->line_address, &h)) {
            /* While a fill is in flight the TAG's state is still I -- the state
             * the device will hold lives on the generation.  Using the tag's
             * state here spawned no eviction at all, and the fill's SF insert
             * then left a permanent entry for a line the device had dropped. */
            tl_dstate_t want = h.state;
            if (h.pending) {
                tl_gen_t *g = tl_dcache_gen(e->dc, h.gen);
                want = g ? g->target : TL_DST_S;
            }
            tl_dstate_t st = tl_dcache_invalidate(e->dc, la->line_address, h.gen);
            if (st == TL_DST_I) st = want;
            spawn_eviction(e, la->line_address, st, h.gen, now);
        }
    }
    uint64_t gen = d->gen;
    if (d->alloc) {
        tl_dc_victim_t v;
        gen = tl_dcache_alloc(e->dc, la->line_address, d->alloc_state, &v);
        if (v.gen && !v.pending) spawn_eviction(e, v.line, v.state, v.gen, now);
        /* a FILLING victim is deferred: tl_dcache_alloc marked evict_after_ready */
        tl_stats_inc(e->st, "fill", TL_SOCK_N, -1, NULL, 1);
    }
    if (d->upgrade) tl_stats_inc(e->st, "upgrade", TL_SOCK_N, -1, NULL, 1);

    tl_txn_t *t = new_txn(e, opc, la->line_address, d->full_line, now);
    if (!t) return;
    t->has_access = 1; t->access_seq = la->access_seq; t->sub_seq = la->sub_seq; t->la = *la;
    /* only a fill or an upgrade owns a generation; an NC write that displaced
     * a device copy must not be mistaken for one */
    t->gen = d->alloc ? gen : (d->upgrade ? d->gen : 0);
    t->alloc = d->alloc; t->alloc_state = d->alloc_state;
    t->upgrade = d->upgrade; t->final_state = d->final_state;
    t->how = how;
    if (d->alloc) map_put(&e->gen_txn, gen, t->id);
    enqueue_on_line(e, t, now);
}

static void handle_sub(tl_engine_t *e, const tl_line_access_t *la, tl_tick_t now)
{
    tl_decision_t d;
    tl_policy_decide(e->cfg.policy, e->have_pred ? &e->pred : NULL, e->dc, la, now, &d);
    if (e->cfg.policy == TL_POLICY_MIX) {
        tl_stats_inc(e->st, "predictor_lookup", TL_SOCK_N, -1, NULL, 1);
        if (d.predictor_hot) tl_stats_inc(e->st, "predictor_hot", TL_SOCK_N, -1, NULL, 1);
    }
    switch (d.kind) {
    case TL_DEC_READY_HIT:
        tl_stats_inc(e->st, "ready_hit", TL_SOCK_N, -1, NULL, 1);
        access_sub_done(e, la, now, "ready_hit");
        break;
    case TL_DEC_LOCAL_WRITE:
        tl_stats_inc(e->st, "local_write", TL_SOCK_N, -1, NULL, 1);
        tl_dcache_set_state(e->dc, d.gen, TL_DST_M);
        access_sub_done(e, la, now, "ready_hit");
        break;
    case TL_DEC_PENDING_HIT:
        tl_stats_inc(e->st, "pending_hit", TL_SOCK_N, -1, NULL, 1);
        park_pending(e, d.gen, la, now);
        break;
    case TL_DEC_TXN:
        issue_txn(e, la, &d, now, "miss");
        break;
    }
}

/* ------------------------------------------------------- a fill lands */

static void resume_pending(tl_engine_t *e, pend_t *p, tl_tick_t now)
{
    tl_dc_hit_t h;
    int hit = tl_dcache_lookup(e->dc, p->la.line_address, &h);
    if (p->la.op == TL_OP_R) {
        /* The data DID arrive at the device; an accepted access is never
         * cancelled, even if the tag has since been replaced (ds s3.5). */
        access_sub_done(e, &p->la, now, "pending_hit");
        return;
    }
    if (hit && h.pending) {
        /* A newer fill for this line is already in flight.  ds s3.5: an access
         * that lands on a pending fill SHARES it.  Allocating here would
         * re-tag a resident line and leave the running generation with no tag
         * and no owner to release it (gate 4: live generations > tags). */
        park_pending(e, h.gen, &p->la, now);
        return;
    }
    tl_decision_t d;
    if (hit) {
        tl_policy_redecide_ready(e->cfg.policy, e->dc, &p->la, h.state, h.gen, &d);
        if (d.kind == TL_DEC_LOCAL_WRITE) {
            tl_stats_inc(e->st, "local_write", TL_SOCK_N, -1, NULL, 1);
            tl_dcache_set_state(e->dc, d.gen, TL_DST_M);
            access_sub_done(e, &p->la, now, "pending_hit");
            return;
        }
    } else {
        /* The tag went away while the fill was in flight: the store has to
         * acquire permission again.  The predictor is NOT touched a second
         * time -- ds s3.4 counts one touch per line_access. */
        memset(&d, 0, sizeof d);
        d.kind = TL_DEC_TXN; d.alloc = 1;
        d.alloc_state = TL_DST_E; d.final_state = TL_DST_M;
        d.full_line = (p->la.byte_mask == TL_FULL_LINE_MASK);
        d.opcode = d.full_line ? TL_OPC_RDOWNNODATA : TL_OPC_RDOWN;
    }
    issue_txn(e, &p->la, &d, now, "pending_hit");
}

static void handle_fill_ready(tl_engine_t *e, uint64_t gen, tl_tick_t now)
{
    tl_gen_t *g = tl_dcache_gen(e->dc, gen);
    if (g && g->evict_after_ready) {
        /* the logical replacement chose this line while its fill was still in
         * flight; the tag already belongs to the new line (ds s3.5) */
        g->evict_after_ready = 0;
        tl_dstate_t st = (g->evict_as != TL_DST_I) ? g->evict_as : g->target;
        spawn_eviction(e, g->line, st, gen, now);
    }
    release_recall_on_gen(e, gen, now);
    uint64_t head = 0;
    if (map_get(&e->pend_map, gen, &head)) {
        map_del(&e->pend_map, gen);
        pend_t *p = (pend_t *)(uintptr_t)head;
        while (p) { pend_t *nx = p->next; resume_pending(e, p, now); free(p); p = nx; }
    }
}

/* --------------------------------------------------------------- issue */

static void handle_issue(tl_engine_t *e, tl_tick_t now)
{
    uint64_t seq = e->la_buf.access_seq;
    tl_stats_access_issued(e->st, seq, e->la_buf.n_sub, (tl_op_t)e->la_buf.op, now);
    map_put(&e->acc_left, seq, e->la_buf.n_sub);
    e->issued++;
    tl_stats_inc(e->st, "issued_accesses", TL_SOCK_N, -1, NULL, 1);

    while (e->la_valid && e->la_buf.access_seq == seq) {
        tl_line_access_t la = e->la_buf;             /* copy: next() overwrites the buffer */
        int r = e->src->next(e->src, &e->la_buf);
        if (r < 0) { fatal(e, "trace: %s", e->src->err); return; }
        e->la_valid = (r == 1);
        e->line_accesses++;
        tl_stats_inc(e->st, "line_accesses", TL_SOCK_N, -1, NULL, 1);
        handle_sub(e, &la, now);
        if (e->fatal) return;
    }

    if (e->la_valid &&
        (tl_heap_size(e->heap) > e->cfg.max_events_live || e->txns_live > e->cfg.max_txns_live)) {
        e->incomplete = 1;                            /* ds s9: stop, report partial, never truncate silently */
        e->la_valid = 0;
    }
    if (e->la_valid) {
        uint64_t idx = e->cfg.issue_clock_instruction ? e->la_buf.instruction_seq : e->la_buf.access_seq;
        tl_heap_push(e->heap, tl_issue_tick(e->t0, idx, e->cfg.rate_num, e->cfg.rate_den),
                     TL_PRIO_ISSUE, EV_ISSUE, NULL, 0);
    } else {
        /* ds s4.2: the issue window closes at the SCHEDULED boundary of N
         * accesses, not at the last completion. */
        uint64_t n = e->cfg.issue_clock_instruction ? e->src->n_instructions : e->src->n_accesses;
        e->t_issue_end = tl_issue_tick(e->t0, n, e->cfg.rate_num, e->cfg.rate_den);
        if (e->t_issue_end < now) e->t_issue_end = now;
        tl_heap_push(e->heap, e->t_issue_end, TL_PRIO_ISSUE, EV_ISSUE_END, NULL, 0);
    }
}

/* --------------------------------------------------------------- run */

tl_engine_t *tl_engine_new(const tl_cfg_t *cfg, const tl_profile_t *prof, tl_addr_map_t *addr, tl_stats_t *st)
{
    tl_engine_t *e = (tl_engine_t *)calloc(1, sizeof *e);
    if (!e) return NULL;
    e->cfg = *cfg; e->prof = prof; e->addr = addr; e->st = st;
    if (!e->cfg.rate_num) e->cfg.rate_num = 1;
    if (!e->cfg.rate_den) e->cfg.rate_den = 1;
    if (!e->cfg.device_ways) e->cfg.device_ways = 4;
    if (!e->cfg.max_events_live) e->cfg.max_events_live = 1ULL << 26;
    if (!e->cfg.max_txns_live) e->cfg.max_txns_live = 1ULL << 24;
    for (int i = 0; i < TL_OPC_N; i++) e->first_txn_tick[i] = UINT64_MAX;
    if (tl_host_init(&e->host, prof, addr)) { free(e); return NULL; }
    tl_stats_bind_host(st, &e->host);
    e->dc = tl_dcache_new(e->cfg.device_cache_bytes, e->cfg.device_ways, 1);
    if (!e->dc) {
        fprintf(stderr, "tl_engine: device_cache_bytes %llu with %u ways is not a power-of-two set count\n",
                (unsigned long long)e->cfg.device_cache_bytes, e->cfg.device_ways);
        tl_host_free(&e->host); free(e); return NULL;
    }
    if (e->cfg.policy == TL_POLICY_MIX) {
        if (tl_predictor_init(&e->pred, (uint32_t)e->cfg.predictor_entries,
                              (uint32_t)e->cfg.promotion_threshold, (uint32_t)e->cfg.counter_max,
                              e->cfg.predictor_seed, e->cfg.predictor_epoch_ticks)) {
            fprintf(stderr, "tl_engine: policy 'mix' needs predictor_entries (a power of two), "
                            "promotion_threshold and counter_max\n");
            tl_dcache_free(e->dc); tl_host_free(&e->host); free(e); return NULL;
        }
        e->have_pred = 1;
    }
    e->heap = tl_heap_new();
    if (!e->heap) { tl_engine_free(e); return NULL; }
    return e;
}

void tl_engine_free(tl_engine_t *e)
{
    if (!e) return;
    for (size_t i = 0; i < e->txns.cap; i++)
        if (e->txns.used[i]) free((void *)(uintptr_t)e->txns.v[i]);
    for (size_t i = 0; i < e->pend_map.cap; i++)
        if (e->pend_map.used[i]) {
            pend_t *p = (pend_t *)(uintptr_t)e->pend_map.v[i];
            while (p) { pend_t *nx = p->next; free(p); p = nx; }
        }
    for (size_t i = 0; i < e->gen_recall.cap; i++)
        if (e->gen_recall.used[i]) {
            tl_wait_t *w = (tl_wait_t *)(uintptr_t)e->gen_recall.v[i];
            while (w) { tl_wait_t *nx = w->next; free(w); w = nx; }
        }
    map_free(&e->txns); map_free(&e->line_tail); map_free(&e->evict_line);
    map_free(&e->gen_recall); map_free(&e->gen_txn);
    map_free(&e->pend_map); map_free(&e->acc_left);
    if (e->heap) tl_heap_free(e->heap);
    if (e->dc) tl_dcache_free(e->dc);
    if (e->have_pred) tl_predictor_free(&e->pred);
    tl_host_free(&e->host);
    free(e);
}

int tl_engine_run(tl_engine_t *e, tl_trace_src_t *src)
{
    e->src = src;
    int rc = src->next(src, &e->la_buf);
    if (rc < 0) { fatal(e, "trace: %s", src->err); return -1; }
    e->la_valid = (rc == 1);
    if (e->la_valid) {
        uint64_t idx = e->cfg.issue_clock_instruction ? e->la_buf.instruction_seq : e->la_buf.access_seq;
        tl_heap_push(e->heap, tl_issue_tick(e->t0, idx, e->cfg.rate_num, e->cfg.rate_den),
                     TL_PRIO_ISSUE, EV_ISSUE, NULL, 0);
    } else {
        e->t_issue_end = e->t0;
        tl_heap_push(e->heap, e->t0, TL_PRIO_ISSUE, EV_ISSUE_END, NULL, 0);
    }

    tl_ev_t ev;
    while (tl_heap_pop(e->heap, &ev)) {
        if (ev.tick < e->now) e->causality_violations++;
        else e->now = ev.tick;
        switch (ev.kind) {
        case EV_ISSUE:
            handle_issue(e, e->now);
            break;
        case EV_NODE_DONE: {
            tl_branch_t *br = (tl_branch_t *)ev.arg;
            tl_txn_t *t = br->txn;
            if (br->fifo) { tl_fifo_note_complete(br->fifo, e->now); br->fifo = NULL; }
            const tl_node_t *n = &t->flow->nodes[br->node];
            if (exec_actions(e, br, n, e->now)) break;      /* parked */
            advance_branch(e, br, n->next, e->now);
            break;
        }
        case EV_FILL_READY:
            handle_fill_ready(e, ev.aux, e->now);
            break;
        case EV_TOR: {
            tl_txn_t *t = txn_of(e, (uint64_t)(uintptr_t)ev.arg);
            if (t) {
                int k = (int)ev.aux;
                tl_cha_t *c = (k == TL_TOR_PRQ) ? tl_host_cha(&e->host, TL_SOCK_LS, t->cha_req)
                            : (k == TL_TOR_RRQ) ? tl_host_cha(&e->host, t->home, t->cha_home)
                                                : tl_host_cha(&e->host, t->ipq_sock, t->ipq_cha);
                tl_tor_alloc(c, (tl_torclass_t)k, e->now);
            }
            break;
        }
        case EV_ISSUE_END:
            tl_stats_note_unfinished(e->st, TL_WIN_ISSUE,
                                     e->issued - tl_stats_access_n(e->st, 2), e->txns_live);
            tl_stats_snapshot(e->st, TL_WIN_ISSUE, e->t_issue_end);
            break;
        default:
            break;
        }
        if (e->fatal) return -1;
    }
    e->t_drain_end = e->now > e->t_issue_end ? e->now : e->t_issue_end;
    tl_stats_note_unfinished(e->st, TL_WIN_ISSUE_DRAIN,
                             e->issued - tl_stats_access_n(e->st, 2), e->txns_live);
    tl_stats_snapshot(e->st, TL_WIN_ISSUE_DRAIN, e->t_drain_end);
    return e->incomplete ? 1 : 0;
}

tl_tick_t tl_engine_t_issue_end(const tl_engine_t *e) { return e->t_issue_end; }
tl_tick_t tl_engine_t_drain_end(const tl_engine_t *e) { return e->t_drain_end; }
void tl_engine_dump_stuck(const tl_engine_t *e, FILE *out)
{
    if (!out) return;
    for (size_t i = 0; i < e->txns.cap; i++) {
        if (!e->txns.used[i]) continue;
        const tl_txn_t *t = (const tl_txn_t *)(uintptr_t)e->txns.v[i];
        fprintf(out, "  stuck txn %llu %s line 0x%llx started=%d branches=%d node=%d "
                     "parked=%d next_same_line=%llu gen=%llu\n",
                (unsigned long long)t->id, t->flow ? t->flow->flow_id : "-",
                (unsigned long long)t->line, t->started, t->branches_live,
                t->park_br ? t->park_node : -1, t->park_br ? 1 : 0,
                (unsigned long long)t->next_same_line, (unsigned long long)t->gen);
    }
}

uint64_t  tl_engine_peak_events(const tl_engine_t *e) { return tl_heap_peak_size(e->heap); }
uint64_t  tl_engine_peak_txns(const tl_engine_t *e) { return e->peak_txns; }
tl_host_t *tl_engine_host(tl_engine_t *e) { return &e->host; }
void tl_engine_set_events_csv(tl_engine_t *e, FILE *f)
{
    e->ev_csv = f;
    if (f) fprintf(f, "tick,txn_id,flow_id,node,event,line\n");
}

tl_dstate_t tl_engine_dcache_state(const tl_engine_t *e, uint64_t line)
{
    tl_dc_hit_t h;
    if (!tl_dcache_lookup(e->dc, line, &h) || h.pending) return TL_DST_I;
    return h.state;
}

tl_tick_t tl_engine_txn_first_tick(const tl_engine_t *e, tl_opcode_t opc)
{
    return (opc >= 0 && opc < TL_OPC_N) ? e->first_txn_tick[opc] : UINT64_MAX;
}

int tl_engine_selfcheck(const tl_engine_t *e, char *why, size_t cap)
{
#define SAY(...) do { snprintf(why, cap, __VA_ARGS__); return 1; } while (0)
    if (why && cap) why[0] = 0;
    if (e->fatal) SAY("engine error: %s", e->fatal_msg);
    if (e->causality_violations) SAY("gate 5: %llu events fired out of tick order",
                                     (unsigned long long)e->causality_violations);
    if (!e->incomplete && e->txns_live) {
        /* Name the first stuck transaction: "N left" is not a diagnosis. */
        const tl_txn_t *st0 = NULL;
        for (size_t i = 0; i < e->txns.cap && !st0; i++)
            if (e->txns.used[i]) st0 = (const tl_txn_t *)(uintptr_t)e->txns.v[i];
        if (st0)
            SAY("gate 4: %llu transactions still in flight after drain; e.g. txn %llu flow %s line 0x%llx "
                "started=%d branches=%d parked_at_node=%d",
                (unsigned long long)e->txns_live, (unsigned long long)st0->id,
                st0->flow ? st0->flow->flow_id : "-", (unsigned long long)st0->line,
                st0->started, st0->branches_live, st0->park_br ? st0->park_node : -1);
        SAY("gate 4: %llu transactions still in flight after drain", (unsigned long long)e->txns_live);
    }
    uint64_t completed = tl_stats_access_n(e->st, 2);
    if (!e->incomplete && completed != e->issued)
        SAY("gate 4: %llu accesses issued, %llu completed",
            (unsigned long long)e->issued, (unsigned long long)completed);
    for (int s = 0; s < TL_SOCK_N; s++) {
        for (int i = 0; i < e->host.n_cha[s]; i++) {
            const tl_cha_t *c = &e->host.cha[s][i];
            for (int k = 0; k < TL_TORCLASS_N; k++)
                if (c->tor[k].live)
                    SAY("gate 4: %s cha%d %s TOR live=%llu after drain",
                        tl_sock_name[s], i, tl_torclass_name[k], (unsigned long long)c->tor[k].live);
            for (int f = 0; f < c->n_fifo; f++) {
                const tl_fifo_t *q = &c->fifo[f];
                if (q->arrivals != q->completions)
                    SAY("gate 3: FIFO %s arrivals=%llu completions=%llu", q->id,
                        (unsigned long long)q->arrivals, (unsigned long long)q->completions);
                if (q->arrivals != q->enqueues || q->enqueues != q->dequeues)
                    SAY("gate 3: FIFO %s arrivals=%llu enqueues=%llu dequeues=%llu", q->id,
                        (unsigned long long)q->arrivals, (unsigned long long)q->enqueues,
                        (unsigned long long)q->dequeues);
            }
            if (c->sf_pending_live)
                SAY("gate 4: %s cha%d has %llu allocations still parked on an SF way",
                    tl_sock_name[s], i, (unsigned long long)c->sf_pending_live);
        }
        for (int i = 0; i < e->host.n_imc[s]; i++) {
            const tl_imc_t *m = &e->host.imc[s][i];
            if (m->rd.arrivals != m->rd.completions)
                SAY("gate 3: FIFO %s arrivals=%llu completions=%llu", m->rd.id,
                    (unsigned long long)m->rd.arrivals, (unsigned long long)m->rd.completions);
            if (!m->shared && m->wr.arrivals != m->wr.completions)
                SAY("gate 3: FIFO %s arrivals=%llu completions=%llu", m->wr.id,
                    (unsigned long long)m->wr.arrivals, (unsigned long long)m->wr.completions);
        }
    }
    if (tl_dcache_tags_live(e->dc) > tl_dcache_capacity_tags(e->dc))
        SAY("gate 6: %llu device tags over a capacity of %llu",
            (unsigned long long)tl_dcache_tags_live(e->dc),
            (unsigned long long)tl_dcache_capacity_tags(e->dc));
    if (!e->incomplete && tl_dcache_gens_live(e->dc) != tl_dcache_tags_live(e->dc))
        SAY("gate 4: %llu live generations against %llu resident tags",
            (unsigned long long)tl_dcache_gens_live(e->dc),
            (unsigned long long)tl_dcache_tags_live(e->dc));
    return 0;
#undef SAY
}
