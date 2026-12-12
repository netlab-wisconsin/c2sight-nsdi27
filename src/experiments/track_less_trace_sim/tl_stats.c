/* tl_stats.c — every ds s5.1 metric, both windows, the long-form result.csv of
 * ds s7.3, plus raw/gates.json (ds s5.3) and raw/module_counters.csv.
 *
 * Two counter sources, kept apart on purpose (ds s5.3 gate 6):
 *   - HOST-derived rows are read straight off tl_host_t at snapshot time: the
 *     SF / LLC / RSF / directory operation counts, the TOR ledger, every FIFO,
 *     and the occupancy integrals the host already maintains.  Nothing here
 *     re-counts them through tl_stats_inc(), which is how a device cache hit
 *     can never be booked as an SF lookup.
 *   - ENGINE-derived rows arrive through tl_stats_inc() into a sparse
 *     (metric, socket, instance, txn_class) map: the things only the engine
 *     knows — accesses, hits, per-opcode transactions, iMC operations by cause.
 *
 * A snapshot APPENDS rows for its window; tl_stats_write only prints them.
 * That is what makes `issue` a real truncation: its rows hold the counters and
 * integrals as of the issue end, and the later `issue_drain` snapshot cannot
 * rewrite them.
 *
 * KNOWN LIMITATION (ds s7.3, "峰值必须从同步时间序列计算"): tl_host_t keeps a
 * per-instance peak only — there is no synchronous socket-wide series — so a
 * `.peak` aggregate over more than one instance is emitted EMPTY with the gate
 * `peak_not_synchronous`, never as a sum of peaks that may never have
 * coincided.  An aggregate over exactly one instance is exact and is emitted.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tl_engine.h"          /* struct tl_cfg */
#include "tl_stats.h"

const char *const tl_win_name[TL_WIN_N] = { "issue", "issue_drain" };

#define TL_NO_BLK   ((size_t)-1)
#define TL_LAT_BINS 2048
#define TL_ACC_N    6           /* read write all ready_hit pending_hit miss */
#define TL_RING_N   (1u << 16)
#define TL_MAX_UNKNOWN 8

/* ------------------------------------------------------------------ types */

typedef struct {
    int    win;
    char   metric[56];
    char   sock[8];
    char   instance[48];
    char   txn_class[24];
    int    have;
    double value;
    int    is_int;
    char   unit[24];
    char   gate[80];
} tl_row_t;

typedef struct {
    char     metric[56];
    int      sock;              /* TL_SOCK_LS / TL_SOCK_RS, or TL_SOCK_N = "na" */
    int      inst;              /* -1 = not per instance */
    char     cls[24];           /* "" = not per class */
    uint64_t v;
} tl_ctr_t;

typedef struct {
    unsigned __int128 sum;      /* exact sum of latencies, in TICKS */
    uint64_t n;
    uint64_t hist[TL_LAT_BINS];
} tl_acc_t;

typedef struct {
    uint64_t  seq;
    tl_tick_t t_issue, t_max;
    uint32_t  n_sub, remaining;
    uint8_t   op, worst;
    uint8_t   used;             /* 0 free, 1 live, 2 tombstone */
} tl_infl_t;

typedef struct { uint64_t seq; tl_tick_t tick; uint8_t used; } tl_ringe_t;

struct tl_stats {
    const tl_profile_t  *prof;
    const struct tl_cfg *cfg;
    tl_host_t           *host;

    tl_row_t *row; size_t n_row, cap_row;

    tl_ctr_t *ce;  size_t cn, ccap;         /* insertion-ordered: emission order */
    int32_t  *cidx; size_t cidx_cap;        /* open-addressed index into ce */

    tl_tick_t t0;
    tl_tick_t win_now[TL_WIN_N];
    int       win_have[TL_WIN_N];
    uint64_t  unfin_acc[TL_WIN_N], unfin_txn[TL_WIN_N];

    tl_acc_t   acc[TL_ACC_N];
    tl_infl_t *infl; size_t infl_cap, infl_live, infl_used;
    tl_ringe_t *ring;
    uint64_t   n_access_issued;

    char unknown[TL_MAX_UNKNOWN][40]; int n_unknown;

    uint64_t sf_end[TL_SOCK_N];             /* live SF entries at the last snapshot */

    int  trace_gate1;                       /* -1 unset (synthetic), 0 fail, 1 pass */
    char trace_gate1_detail[192];
};

static const char *const ACC_CLASS[TL_ACC_N] = {
    "read", "write", "all", "ready_hit", "pending_hit", "miss" };

/* Engine-side metrics, pre-registered at zero so a row exists even when the
 * engine never reaches that path (ds s5.3 gate 10: a missing metric and a
 * measured zero are different statements, and the schema must carry both). */
static const char *const ENGINE_METRIC[] = {
    "issued_accesses", "completed_accesses", "line_accesses", "ready_hit", "pending_hit",
    "local_write", "fill", "upgrade", "clean_evict", "dirty_evict", "back_invalidation",
    "dirty_recall", "predictor_lookup", "predictor_hot", "dir_lookup",
    "imc_read", "imc_write", "imc_bytes_read", "imc_bytes_written" };
#define N_ENGINE_METRIC ((int)(sizeof ENGINE_METRIC / sizeof ENGINE_METRIC[0]))

/* Host-derived operation counts, per (socket, CHA). */
static const char *const HOST_CNT[] = {
    "sf_lookup", "sf_insert", "sf_update", "sf_remove", "sf_eviction", "sf_way_wait",
    "llc_lookup", "llc_hit", "llc_deposit", "llc_dirty_eviction", "llc_remove",
    "rsf_lookup", "rsf_insert", "rsf_remove" };
#define N_HOST_CNT ((int)(sizeof HOST_CNT / sizeof HOST_CNT[0]))

static uint64_t cha_cnt(const tl_cha_t *c, int k)
{
    switch (k) {
    case 0:  return c->sfs.lookups;
    case 1:  return c->sfs.inserts;
    case 2:  return c->sfs.updates;
    case 3:  return c->sfs.removes;
    case 4:  return c->sfs.evictions_started;
    case 5:  return c->sfs.way_waits;
    case 6:  return c->llc_lookups;
    case 7:  return c->llc_hits;
    case 8:  return c->llc_deposits;
    case 9:  return c->llc_dirty_evictions;
    case 10: return c->llc_removes;
    case 11: return c->rsf_lookups;
    case 12: return c->rsf_inserts;
    default: return k == 13 ? c->rsf_removes : 0;
    }
}

/* ------------------------------------------------------------------ time */

/* The one tick->ns conversion that accepts a fractional tick count; the
 * integer form is tl_ticks_to_ns() and both use the same constant. */
static double tick_ns(double ticks)
{
    return ticks * 1e9 / ((double)TL_UNCORE_HZ * (double)TL_TICKS_PER_CYCLE);
}

static double i128_d(unsigned __int128 v)
{
    return (double)(uint64_t)(v >> 64) * 18446744073709551616.0 + (double)(uint64_t)v;
}

/* ------------------------------------------------------------------ rows */

static void add_row(tl_stats_t *s, int win, const char *metric, const char *sock,
                    const char *inst, const char *cls, int have, double v, int is_int,
                    const char *unit, const char *gate)
{
    if (!s) return;
    if (s->n_row == s->cap_row) {
        size_t nc = s->cap_row ? s->cap_row * 2 : 1024;
        tl_row_t *nr = (tl_row_t *)realloc(s->row, nc * sizeof *nr);
        if (!nr) return;
        s->row = nr; s->cap_row = nc;
    }
    tl_row_t *r = &s->row[s->n_row++];
    memset(r, 0, sizeof *r);
    r->win = win;
    snprintf(r->metric,    sizeof r->metric,    "%s", metric);
    snprintf(r->sock,      sizeof r->sock,      "%s", sock ? sock : "na");
    snprintf(r->instance,  sizeof r->instance,  "%s", inst ? inst : "");
    snprintf(r->txn_class, sizeof r->txn_class, "%s", cls  ? cls  : "");
    r->have   = have ? 1 : 0;
    r->value  = r->have ? v : 0.0;
    r->is_int = is_int ? 1 : 0;
    snprintf(r->unit, sizeof r->unit, "%s", unit);
    /* an empty value MUST carry a gate (ds s7.3) -- never leave both blank */
    if (!r->have) snprintf(r->gate, sizeof r->gate, "%s", (gate && *gate) ? gate : "no_sample");
    else if (gate && *gate) snprintf(r->gate, sizeof r->gate, "%s", gate);
}

static int row_dup(const tl_stats_t *s, size_t blk, const char *metric, const char *sock,
                   const char *inst, const char *cls, const char *unit)
{
    for (size_t i = blk; i < s->n_row; i++) {
        const tl_row_t *r = &s->row[i];
        if (!strcmp(r->metric, metric) && !strcmp(r->sock, sock) &&
            !strcmp(r->instance, inst) && !strcmp(r->txn_class, cls) && !strcmp(r->unit, unit))
            return 1;
    }
    return 0;
}

/* Every `.count` row is twinned with a count/Maccess row (ds s5.1: "所有 count
 * 报绝对值及每百万 ROI memory accesses 的归一化值").  ONLY a row whose unit is
 * `count` is twinned: a `bytes` row normalised the same way would be bytes per
 * Maccess, and `bytes/Maccess` is not a unit this schema has (ds s7.3), so
 * labelling it `count/Maccess` would be a false unit on a real number. */
static void add_count(tl_stats_t *s, int win, size_t blk, const char *base, const char *sock,
                      const char *inst, const char *cls, uint64_t v, const char *unit,
                      uint64_t issued)
{
    char m[56];
    snprintf(m, sizeof m, "%s.count", base);
    if (blk != TL_NO_BLK && row_dup(s, blk, m, sock, inst, cls, unit)) return;
    add_row(s, win, m, sock, inst, cls, 1, (double)v, 1, unit, "");
    if (strcmp(unit, "count")) return;
    if (issued) add_row(s, win, m, sock, inst, cls, 1, (double)v * 1e6 / (double)issued, 0,
                        "count/Maccess", "");
    else        add_row(s, win, m, sock, inst, cls, 0, 0.0, 0, "count/Maccess", "no_sample");
}

/* ------------------------------------------------------- engine counter map */

static uint64_t fnv_str(uint64_t h, const char *s)
{
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
    return h;
}

static uint64_t ctr_hash(const char *m, int sock, int inst, const char *cls)
{
    uint64_t h = 1469598103934665603ULL;
    h = fnv_str(h, m);
    h ^= (uint64_t)(sock + 1) * 0x9e3779b97f4a7c15ULL; h *= 1099511628211ULL;
    h ^= (uint64_t)(inst + 2) * 0xc2b2ae3d27d4eb4fULL; h *= 1099511628211ULL;
    return fnv_str(h, cls);
}

static int ctr_reindex(tl_stats_t *s, size_t want)
{
    size_t nc = s->cidx_cap ? s->cidx_cap : 256;
    while (nc < want * 2) nc *= 2;
    int32_t *ni = (int32_t *)malloc(nc * sizeof *ni);
    if (!ni) return -1;
    for (size_t i = 0; i < nc; i++) ni[i] = -1;
    free(s->cidx); s->cidx = ni; s->cidx_cap = nc;
    for (size_t i = 0; i < s->cn; i++) {
        uint64_t h = ctr_hash(s->ce[i].metric, s->ce[i].sock, s->ce[i].inst, s->ce[i].cls);
        size_t j = (size_t)h & (nc - 1);
        while (s->cidx[j] >= 0) j = (j + 1) & (nc - 1);
        s->cidx[j] = (int32_t)i;
    }
    return 0;
}

static size_t ctr_get(tl_stats_t *s, const char *m, int sock, int inst, const char *cls, int create)
{
    if (!s->cidx_cap && ctr_reindex(s, 128) < 0) return TL_NO_BLK;
    uint64_t h = ctr_hash(m, sock, inst, cls);
    size_t j = (size_t)h & (s->cidx_cap - 1);
    while (s->cidx[j] >= 0) {
        tl_ctr_t *e = &s->ce[s->cidx[j]];
        if (e->sock == sock && e->inst == inst && !strcmp(e->metric, m) && !strcmp(e->cls, cls))
            return (size_t)s->cidx[j];
        j = (j + 1) & (s->cidx_cap - 1);
    }
    if (!create) return TL_NO_BLK;
    if (s->cn == s->ccap) {
        size_t nc = s->ccap ? s->ccap * 2 : 128;
        tl_ctr_t *ne = (tl_ctr_t *)realloc(s->ce, nc * sizeof *ne);
        if (!ne) return TL_NO_BLK;
        s->ce = ne; s->ccap = nc;
    }
    tl_ctr_t *e = &s->ce[s->cn];
    memset(e, 0, sizeof *e);
    snprintf(e->metric, sizeof e->metric, "%s", m);
    snprintf(e->cls, sizeof e->cls, "%s", cls);
    e->sock = sock; e->inst = inst; e->v = 0;
    size_t at = s->cn++;
    if (s->cn * 10 >= s->cidx_cap * 7) {
        if (ctr_reindex(s, s->cn) < 0) return at;
    } else {
        s->cidx[j] = (int32_t)at;
    }
    return at;
}

static uint64_t ctr_total(const tl_stats_t *s, const char *m)
{
    uint64_t t = 0;
    for (size_t i = 0; i < s->cn; i++) if (!strcmp(s->ce[i].metric, m)) t += s->ce[i].v;
    return t;
}

void tl_stats_inc(tl_stats_t *s, const char *metric, tl_sock_t sock, int instance,
                  const char *txn_class, uint64_t by)
{
    if (!s || !metric || !*metric) return;
    int sk = (sock == TL_SOCK_LS || sock == TL_SOCK_RS) ? (int)sock : (int)TL_SOCK_N;
    size_t i = ctr_get(s, metric, sk, instance < 0 ? -1 : instance,
                       txn_class ? txn_class : "", 1);
    if (i != TL_NO_BLK) s->ce[i].v += by;
}

/* ------------------------------------------------------- access latency (D12) */

static int lat_bin(tl_tick_t t)
{
    if (t == 0) return 0;
    double b = 8.0 * log2((double)t);
    if (b <= 0.0) return 0;
    int i = (int)b;
    return i > TL_LAT_BINS - 1 ? TL_LAT_BINS - 1 : i;
}

/* p95 = the UPPER edge of the bin the 95th percentile falls in, in ns. */
static double lat_p95_ns(const uint64_t *hist, int nbin, uint64_t n, int log2_style)
{
    if (!n) return 0.0;
    unsigned __int128 need = ((unsigned __int128)n * 95 + 99) / 100;
    unsigned __int128 cum = 0;
    int b = nbin - 1;
    for (int i = 0; i < nbin; i++) {
        cum += hist[i];
        if (cum >= need) { b = i; break; }
    }
    tl_tick_t edge;
    if (log2_style) {
        edge = (b >= 63) ? UINT64_MAX : (tl_tick_t)1 << (b + 1);
    } else {
        /* casting a double past UINT64_MAX is undefined, and 2^((b+1)/8) does
         * pass it for a bin above 511 -- clamp instead of trusting the cast */
        double e = pow(2.0, (double)(b + 1) / 8.0);
        edge = (e >= 18446744073709551616.0) ? UINT64_MAX : (tl_tick_t)ceil(e);
    }
    return tl_ticks_to_ns(edge);
}

static size_t infl_slot(const tl_stats_t *s, uint64_t seq)
{
    return (size_t)(tl_splitmix64(seq) & (s->infl_cap - 1));
}

/* Rebuild the table.  Completed accesses leave TOMBSTONES, and tombstones count
 * against the load factor, so a table that only ever doubled would grow with the
 * number of accesses EVER issued (44 MB of table for 2 M accesses that were
 * never more than one deep) instead of with the number in flight.  So: double
 * only while the LIVE set is over 35 % of the table, and otherwise rebuild at
 * the same capacity, which just drops the tombstones.  The 35 % ceiling leaves
 * at least 0.65*cap free slots afterwards, so the rebuild is amortised O(1) and
 * the probe loop in tl_stats_access_issued always terminates. */
static int infl_grow(tl_stats_t *s)
{
    size_t nc = s->infl_cap ? s->infl_cap : 1024;
    while (nc * 35 < (s->infl_live + 1) * 100) nc *= 2;
    tl_infl_t *ni = (tl_infl_t *)calloc(nc, sizeof *ni);
    if (!ni) return -1;
    tl_infl_t *old = s->infl; size_t oc = s->infl_cap;
    s->infl = ni; s->infl_cap = nc; s->infl_used = s->infl_live;
    for (size_t i = 0; i < oc; i++) {
        if (old[i].used != 1) continue;
        size_t j = infl_slot(s, old[i].seq);
        while (s->infl[j].used) j = (j + 1) & (nc - 1);
        s->infl[j] = old[i];
    }
    free(old);
    return 0;
}

static tl_infl_t *infl_find(tl_stats_t *s, uint64_t seq)
{
    if (!s->infl_cap) return NULL;
    size_t j = infl_slot(s, seq);
    for (size_t k = 0; k < s->infl_cap; k++) {
        tl_infl_t *e = &s->infl[j];
        if (!e->used) return NULL;
        if (e->used == 1 && e->seq == seq) return e;
        j = (j + 1) & (s->infl_cap - 1);
    }
    return NULL;
}

static void ring_put(tl_stats_t *s, uint64_t seq, tl_tick_t tick)
{
    if (!s->ring) return;
    tl_ringe_t *e = &s->ring[seq & (TL_RING_N - 1)];
    e->seq = seq; e->tick = tick; e->used = 1;
}

static void acc_add(tl_stats_t *s, int cls, tl_tick_t lat)
{
    if (cls < 0 || cls >= TL_ACC_N) return;
    tl_acc_t *a = &s->acc[cls];
    a->sum += (unsigned __int128)lat;
    a->n++;
    a->hist[lat_bin(lat)]++;
}

static void acc_complete(tl_stats_t *s, tl_infl_t *e)
{
    tl_tick_t lat = e->t_max >= e->t_issue ? e->t_max - e->t_issue : 0;
    acc_add(s, e->op == TL_OP_W ? 1 : 0, lat);
    acc_add(s, 2, lat);
    acc_add(s, 3 + (int)e->worst, lat);
    ring_put(s, e->seq, e->t_max);
    e->used = 2;                       /* tombstone: the slot stays probed-through */
    if (s->infl_live) s->infl_live--;
}

void tl_stats_access_issued(tl_stats_t *s, uint64_t access_seq, uint32_t n_sub, tl_op_t op,
                            tl_tick_t t_issue)
{
    if (!s) return;
    s->n_access_issued++;
    if (!s->infl_cap && infl_grow(s) < 0) return;
    if ((s->infl_used + 1) * 10 >= s->infl_cap * 7 && infl_grow(s) < 0) return;
    size_t j = infl_slot(s, access_seq);
    while (s->infl[j].used == 1) {
        if (s->infl[j].seq == access_seq) return;         /* duplicate issue: ignore */
        j = (j + 1) & (s->infl_cap - 1);
    }
    if (!s->infl[j].used) s->infl_used++;
    tl_infl_t *e = &s->infl[j];
    e->seq = access_seq; e->t_issue = t_issue; e->t_max = t_issue;
    e->n_sub = n_sub; e->remaining = n_sub;
    e->op = (uint8_t)(op == TL_OP_W ? TL_OP_W : TL_OP_R);
    e->worst = 0; e->used = 1;
    s->infl_live++;
    /* An access with no line sub-accesses has nothing to wait for. */
    if (n_sub == 0) acc_complete(s, e);
}

void tl_stats_access_sub_done(tl_stats_t *s, uint64_t access_seq, uint32_t sub_seq,
                              tl_tick_t now, const char *how)
{
    (void)sub_seq;                     /* sub identity is not tracked: only the count and the max */
    if (!s) return;
    tl_infl_t *e = infl_find(s, access_seq);
    if (!e) return;
    if (now > e->t_max) e->t_max = now;
    uint8_t rank = 0;                  /* miss > pending_hit > ready_hit */
    if (how) {
        if (!strcmp(how, "miss")) rank = 2;
        else if (!strcmp(how, "pending_hit")) rank = 1;
    }
    if (rank > e->worst) e->worst = rank;
    if (e->remaining) e->remaining--;
    if (e->remaining == 0) acc_complete(s, e);
}

/* ------------------------------------------------------------------ life */

tl_stats_t *tl_stats_new(const tl_profile_t *p, const struct tl_cfg *cfg)
{
    tl_stats_t *s = (tl_stats_t *)calloc(1, sizeof *s);
    if (s) s->trace_gate1 = -1;             /* unset until the loader speaks */
    if (!s) return NULL;
    s->prof = p; s->cfg = cfg;
    s->ring = (tl_ringe_t *)calloc(TL_RING_N, sizeof *s->ring);
    if (!s->ring) { free(s); return NULL; }
    for (int i = 0; i < N_ENGINE_METRIC; i++)
        (void)ctr_get(s, ENGINE_METRIC[i], (int)TL_SOCK_N, -1, "", 1);
    for (int i = 0; i < TL_OPC_N; i++) {
        char m[56];
        snprintf(m, sizeof m, "txn_%s", tl_opcode_name[i]);
        (void)ctr_get(s, m, (int)TL_SOCK_N, -1, "", 1);
    }
    return s;
}

void tl_stats_free(tl_stats_t *s)
{
    if (!s) return;
    free(s->row); free(s->ce); free(s->cidx); free(s->infl); free(s->ring);
    free(s);
}

void tl_stats_bind_host(tl_stats_t *s, tl_host_t *h) { if (s) s->host = h; }

void tl_stats_note_unknown_latency(tl_stats_t *s, const char *module_id)
{
    if (!s || !module_id || !*module_id) return;
    for (int i = 0; i < s->n_unknown; i++) if (!strcmp(s->unknown[i], module_id)) return;
    if (s->n_unknown >= TL_MAX_UNKNOWN) return;
    snprintf(s->unknown[s->n_unknown], sizeof s->unknown[0], "%s", module_id);
    s->n_unknown++;
}

/* --------------------------------------------------------------- emitters */

static const char *sock_str(int s) { return s == (int)TL_SOCK_N ? "na" : tl_sock_name[s]; }

/* An engine counter's instance is an integer; the metric family says what it
 * numbers.  Only the iMC metrics are per-iMC; everything else that carries an
 * instance is per-CHA. */
static void engine_inst(const char *metric, int inst, char *out, size_t n)
{
    if (inst < 0) { out[0] = 0; return; }
    if (!strncmp(metric, "imc", 3)) snprintf(out, n, "imc%d", inst);
    else                            snprintf(out, n, "cha%d", inst);
}

static const char *engine_unit(const char *m)
{
    return (!strcmp(m, "imc_bytes_read") || !strcmp(m, "imc_bytes_written")) ? "bytes" : "count";
}

static void emit_engine(tl_stats_t *s, int win, uint64_t issued)
{
    if (!s->cn) return;
    uint8_t *done = (uint8_t *)calloc(s->cn, 1);
    if (!done) return;
    for (size_t i = 0; i < s->cn; i++) {
        if (done[i]) continue;
        const char *m = s->ce[i].metric;
        const char *unit = engine_unit(m);
        size_t blk = s->n_row;
        uint64_t total = 0, per_sock[TL_SOCK_N] = { 0, 0 };
        int have_sock[TL_SOCK_N] = { 0, 0 }, any_sock = 0;
        for (size_t j = i; j < s->cn; j++) {
            if (done[j] || strcmp(s->ce[j].metric, m)) continue;
            done[j] = 1;
            const tl_ctr_t *e = &s->ce[j];
            char inst[48];
            engine_inst(m, e->inst, inst, sizeof inst);
            if (e->inst >= 0 || e->cls[0] || e->sock != (int)TL_SOCK_N)
                add_count(s, win, blk, m, sock_str(e->sock), inst, e->cls, e->v, unit, issued);
            if (e->sock != (int)TL_SOCK_N) { per_sock[e->sock] += e->v; have_sock[e->sock] = 1; any_sock = 1; }
            total += e->v;
        }
        for (int k = 0; k < TL_SOCK_N; k++)
            if (have_sock[k]) add_count(s, win, blk, m, tl_sock_name[k], "", "", per_sock[k], unit, issued);
        add_count(s, win, blk, m, any_sock ? "all" : "na", "", "", total, unit, issued);
    }
    free(done);
}

static void emit_host_counts(tl_stats_t *s, int win, uint64_t issued)
{
    tl_host_t *h = s->host;
    for (int k = 0; k < N_HOST_CNT; k++) {
        uint64_t total = 0;
        for (int sk = 0; sk < TL_SOCK_N; sk++) {
            if (h->n_cha[sk] <= 0) continue;
            uint64_t ssum = 0;
            for (int i = 0; i < h->n_cha[sk]; i++) {
                char inst[48];
                snprintf(inst, sizeof inst, "cha%d", i);
                uint64_t v = cha_cnt(&h->cha[sk][i], k);
                add_count(s, win, TL_NO_BLK, HOST_CNT[k], tl_sock_name[sk], inst, "", v, "count", issued);
                ssum += v;
            }
            add_count(s, win, TL_NO_BLK, HOST_CNT[k], tl_sock_name[sk], "", "", ssum, "count", issued);
            total += ssum;
        }
        add_count(s, win, TL_NO_BLK, HOST_CNT[k], "all", "", "", total, "count", issued);
    }
    /* The in-memory directory is host-global in this model (ds s3.2.1: it is
     * unbounded and not per CHA), so it has no per-instance row. */
    add_count(s, win, TL_NO_BLK, "dir_update", "all", "", "", h->dir_updates, "count", issued);
}

static void emit_tor(tl_stats_t *s, int win, uint64_t issued, tl_tick_t dur)
{
    tl_host_t *h = s->host;
    static const char *const ALIAS_A[TL_TORCLASS_N] = { "tor_alloc_prq", "tor_alloc_rrq", "tor_alloc_ipq" };
    static const char *const ALIAS_F[TL_TORCLASS_N] = { "tor_free_prq",  "tor_free_rrq",  "tor_free_ipq"  };

    for (int kk = 0; kk < TL_TORCLASS_N; kk++) {
        const char *cls = tl_torclass_name[kk];
        uint64_t t_alloc = 0, t_free = 0, t_peak_n = 0;
        double   t_area = 0.0, t_res_sum = 0.0;
        uint64_t t_res_n = 0, t_peak = 0;
        uint64_t hist_all[TL_RES_BINS];
        memset(hist_all, 0, sizeof hist_all);
        for (int sk = 0; sk < TL_SOCK_N; sk++) {
            if (h->n_cha[sk] <= 0) continue;
            uint64_t s_alloc = 0, s_free = 0, s_peak = 0, s_res_n = 0, s_peak_n = 0;
            double   s_area = 0.0, s_res_sum = 0.0;
            uint64_t hist_s[TL_RES_BINS];
            memset(hist_s, 0, sizeof hist_s);
            for (int i = 0; i < h->n_cha[sk]; i++) {
                const tl_tor_stats_t *t = &h->cha[sk][i].tor[kk];
                char inst[48];
                snprintf(inst, sizeof inst, "cha%d", i);
                add_count(s, win, TL_NO_BLK, "tor_alloc", tl_sock_name[sk], inst, cls, t->allocs, "count", issued);
                add_count(s, win, TL_NO_BLK, "tor_free",  tl_sock_name[sk], inst, cls, t->frees,  "count", issued);
                add_count(s, win, TL_NO_BLK, ALIAS_A[kk], tl_sock_name[sk], inst, "",  t->allocs, "count", issued);
                add_count(s, win, TL_NO_BLK, ALIAS_F[kk], tl_sock_name[sk], inst, "",  t->frees,  "count", issued);
                double area = i128_d(t->area);
                if (dur) add_row(s, win, "tor_live.mean", tl_sock_name[sk], inst, cls, 1, area / (double)dur, 0, "entries", "");
                else     add_row(s, win, "tor_live.mean", tl_sock_name[sk], inst, cls, 0, 0, 0, "entries", "no_sample");
                add_row(s, win, "tor_live.peak", tl_sock_name[sk], inst, cls, 1, (double)t->peak, 1, "entries", "");
                add_row(s, win, "tor_live.area", tl_sock_name[sk], inst, cls, 1,
                        area / (double)TL_TICKS_PER_CYCLE, 0, "entries*uncore_cycle", "");
                double rs = i128_d(t->sum_residency);
                if (t->frees) {
                    add_row(s, win, "tor_residency.mean", tl_sock_name[sk], inst, cls, 1,
                            tick_ns(rs / (double)t->frees), 0, "ns", "");
                    add_row(s, win, "tor_residency.p95", tl_sock_name[sk], inst, cls, 1,
                            lat_p95_ns(t->res_hist, TL_RES_BINS, t->frees, 0), 0, "ns", "");
                } else {
                    add_row(s, win, "tor_residency.mean", tl_sock_name[sk], inst, cls, 0, 0, 0, "ns", "no_sample");
                    add_row(s, win, "tor_residency.p95",  tl_sock_name[sk], inst, cls, 0, 0, 0, "ns", "no_sample");
                }
                s_alloc += t->allocs; s_free += t->frees; s_area += area;
                s_res_sum += rs; s_res_n += t->frees; s_peak = t->peak > s_peak ? t->peak : s_peak;
                s_peak_n++;
                for (int b = 0; b < TL_RES_BINS; b++) hist_s[b] += t->res_hist[b];
            }
            /* per-socket aggregate */
            add_count(s, win, TL_NO_BLK, "tor_alloc", tl_sock_name[sk], "", cls, s_alloc, "count", issued);
            add_count(s, win, TL_NO_BLK, "tor_free",  tl_sock_name[sk], "", cls, s_free,  "count", issued);
            add_count(s, win, TL_NO_BLK, ALIAS_A[kk], tl_sock_name[sk], "", "",  s_alloc, "count", issued);
            add_count(s, win, TL_NO_BLK, ALIAS_F[kk], tl_sock_name[sk], "", "",  s_free,  "count", issued);
            if (dur) add_row(s, win, "tor_live.mean", tl_sock_name[sk], "", cls, 1, s_area / (double)dur, 0, "entries", "");
            else     add_row(s, win, "tor_live.mean", tl_sock_name[sk], "", cls, 0, 0, 0, "entries", "no_sample");
            if (s_peak_n == 1) add_row(s, win, "tor_live.peak", tl_sock_name[sk], "", cls, 1, (double)s_peak, 1, "entries", "");
            else               add_row(s, win, "tor_live.peak", tl_sock_name[sk], "", cls, 0, 0, 1, "entries", "peak_not_synchronous");
            add_row(s, win, "tor_live.area", tl_sock_name[sk], "", cls, 1,
                    s_area / (double)TL_TICKS_PER_CYCLE, 0, "entries*uncore_cycle", "");
            if (s_res_n) {
                add_row(s, win, "tor_residency.mean", tl_sock_name[sk], "", cls, 1,
                        tick_ns(s_res_sum / (double)s_res_n), 0, "ns", "");
                add_row(s, win, "tor_residency.p95", tl_sock_name[sk], "", cls, 1,
                        lat_p95_ns(hist_s, TL_RES_BINS, s_res_n, 0), 0, "ns", "");
            } else {
                add_row(s, win, "tor_residency.mean", tl_sock_name[sk], "", cls, 0, 0, 0, "ns", "no_sample");
                add_row(s, win, "tor_residency.p95",  tl_sock_name[sk], "", cls, 0, 0, 0, "ns", "no_sample");
            }
            t_alloc += s_alloc; t_free += s_free; t_area += s_area;
            t_res_sum += s_res_sum; t_res_n += s_res_n; t_peak_n += s_peak_n;
            t_peak = s_peak > t_peak ? s_peak : t_peak;
            for (int b = 0; b < TL_RES_BINS; b++) hist_all[b] += hist_s[b];
        }
        /* all-socket aggregate */
        add_count(s, win, TL_NO_BLK, "tor_alloc", "all", "", cls, t_alloc, "count", issued);
        add_count(s, win, TL_NO_BLK, "tor_free",  "all", "", cls, t_free,  "count", issued);
        add_count(s, win, TL_NO_BLK, ALIAS_A[kk], "all", "", "",  t_alloc, "count", issued);
        add_count(s, win, TL_NO_BLK, ALIAS_F[kk], "all", "", "",  t_free,  "count", issued);
        if (dur) add_row(s, win, "tor_live.mean", "all", "", cls, 1, t_area / (double)dur, 0, "entries", "");
        else     add_row(s, win, "tor_live.mean", "all", "", cls, 0, 0, 0, "entries", "no_sample");
        if (t_peak_n == 1) add_row(s, win, "tor_live.peak", "all", "", cls, 1, (double)t_peak, 1, "entries", "");
        else               add_row(s, win, "tor_live.peak", "all", "", cls, 0, 0, 1, "entries", "peak_not_synchronous");
        add_row(s, win, "tor_live.area", "all", "", cls, 1,
                t_area / (double)TL_TICKS_PER_CYCLE, 0, "entries*uncore_cycle", "");
        if (t_res_n) {
            add_row(s, win, "tor_residency.mean", "all", "", cls, 1,
                    tick_ns(t_res_sum / (double)t_res_n), 0, "ns", "");
            add_row(s, win, "tor_residency.p95", "all", "", cls, 1,
                    lat_p95_ns(hist_all, TL_RES_BINS, t_res_n, 0), 0, "ns", "");
        } else {
            add_row(s, win, "tor_residency.mean", "all", "", cls, 0, 0, 0, "ns", "no_sample");
            add_row(s, win, "tor_residency.p95",  "all", "", cls, 0, 0, 0, "ns", "no_sample");
        }
    }
    /* class-collapsed totals, so a reader that does not split by class still
     * finds tor_alloc / tor_free with an empty txn_class. */
    for (int which = 0; which < 2; which++) {
        const char *m = which ? "tor_free" : "tor_alloc";
        uint64_t total = 0;
        for (int sk = 0; sk < TL_SOCK_N; sk++) {
            if (h->n_cha[sk] <= 0) continue;
            uint64_t ssum = 0;
            for (int i = 0; i < h->n_cha[sk]; i++) {
                uint64_t v = 0;
                for (int kk = 0; kk < TL_TORCLASS_N; kk++)
                    v += which ? h->cha[sk][i].tor[kk].frees : h->cha[sk][i].tor[kk].allocs;
                char inst[48];
                snprintf(inst, sizeof inst, "cha%d", i);
                add_count(s, win, TL_NO_BLK, m, tl_sock_name[sk], inst, "", v, "count", issued);
                ssum += v;
            }
            add_count(s, win, TL_NO_BLK, m, tl_sock_name[sk], "", "", ssum, "count", issued);
            total += ssum;
        }
        add_count(s, win, TL_NO_BLK, m, "all", "", "", total, "count", issued);
    }
}

static void emit_sf_integrals(tl_stats_t *s, int win, tl_tick_t dur)
{
    tl_host_t *h = s->host;
    /* 0 = live, 1 = reserved */
    for (int what = 0; what < 2; what++) {
        const char *base_mean = what ? "sf_reserved.mean" : "sf_live.mean";
        const char *base_peak = what ? "sf_reserved.peak" : "sf_live.peak";
        const char *base_end  = what ? "sf_reserved.end"  : "sf_live.end";
        const char *base_area = what ? "sf_reserved.area" : "sf_live.area";
        double t_area = 0.0; uint64_t t_end = 0, t_peak = 0, t_n = 0;
        for (int sk = 0; sk < TL_SOCK_N; sk++) {
            if (h->n_cha[sk] <= 0) continue;
            double s_area = 0.0; uint64_t s_end = 0, s_peak = 0, s_n = 0;
            for (int i = 0; i < h->n_cha[sk]; i++) {
                const tl_sf_stats_t *f = &h->cha[sk][i].sfs;
                uint64_t cur  = what ? f->reserved : f->live;
                uint64_t peak = what ? f->peak_reserved : f->peak_live;
                double   area = i128_d(what ? f->area_reserved : f->area_live);
                char inst[48];
                snprintf(inst, sizeof inst, "cha%d", i);
                if (dur) add_row(s, win, base_mean, tl_sock_name[sk], inst, "", 1, area / (double)dur, 0, "entries", "");
                else     add_row(s, win, base_mean, tl_sock_name[sk], inst, "", 0, 0, 0, "entries", "no_sample");
                add_row(s, win, base_peak, tl_sock_name[sk], inst, "", 1, (double)peak, 1, "entries", "");
                add_row(s, win, base_end,  tl_sock_name[sk], inst, "", 1, (double)cur, 1, "entries", "");
                add_row(s, win, base_area, tl_sock_name[sk], inst, "", 1,
                        area / (double)TL_TICKS_PER_CYCLE, 0, "entries*uncore_cycle", "");
                s_area += area; s_end += cur; s_n++;
                s_peak = peak > s_peak ? peak : s_peak;
            }
            if (dur) add_row(s, win, base_mean, tl_sock_name[sk], "", "", 1, s_area / (double)dur, 0, "entries", "");
            else     add_row(s, win, base_mean, tl_sock_name[sk], "", "", 0, 0, 0, "entries", "no_sample");
            if (s_n == 1) add_row(s, win, base_peak, tl_sock_name[sk], "", "", 1, (double)s_peak, 1, "entries", "");
            else          add_row(s, win, base_peak, tl_sock_name[sk], "", "", 0, 0, 1, "entries", "peak_not_synchronous");
            add_row(s, win, base_end, tl_sock_name[sk], "", "", 1, (double)s_end, 1, "entries", "");
            add_row(s, win, base_area, tl_sock_name[sk], "", "", 1,
                    s_area / (double)TL_TICKS_PER_CYCLE, 0, "entries*uncore_cycle", "");
            t_area += s_area; t_end += s_end; t_n += s_n;
            t_peak = s_peak > t_peak ? s_peak : t_peak;
            if (!what) s->sf_end[sk] = s_end;
        }
        if (dur) add_row(s, win, base_mean, "all", "", "", 1, t_area / (double)dur, 0, "entries", "");
        else     add_row(s, win, base_mean, "all", "", "", 0, 0, 0, "entries", "no_sample");
        if (t_n == 1) add_row(s, win, base_peak, "all", "", "", 1, (double)t_peak, 1, "entries", "");
        else          add_row(s, win, base_peak, "all", "", "", 0, 0, 1, "entries", "peak_not_synchronous");
        add_row(s, win, base_end, "all", "", "", 1, (double)t_end, 1, "entries", "");
        add_row(s, win, base_area, "all", "", "", 1,
                t_area / (double)TL_TICKS_PER_CYCLE, 0, "entries*uncore_cycle", "");
    }
    /* ds s5.1's "set occupancy 分布": how the SF pressure is DISTRIBUTED across
     * sets, which is what separates a capacity limit from a conflict limit.  A
     * CHA-wide mean hides one fully-thrashing set completely.  One row per
     * occupancy level per CHA, plus the two summary counts. */
    {
        for (int sk = 0; sk < TL_SOCK_N; sk++) {
            if (h->n_cha[sk] <= 0) continue;
            uint64_t s_full = 0, s_empty = 0, s_sets = 0;
            for (int i = 0; i < h->n_cha[sk]; i++) {
                const tl_cha_t *c = &h->cha[sk][i];
                uint64_t hist[65];
                uint32_t cap = c->sf_ways < 64 ? c->sf_ways : 64;
                memset(hist, 0, sizeof hist);
                for (uint32_t set = 0; set < c->sf_sets; set++) {
                    uint32_t n = tl_sf_set_live(c, set);
                    hist[n > cap ? cap : n]++;
                }
                char inst[48];
                snprintf(inst, sizeof inst, "cha%d", i);
                for (uint32_t n = 0; n <= cap; n++) {
                    if (!hist[n]) continue;
                    char cls[24];
                    snprintf(cls, sizeof cls, "ways_used=%u", n);
                    add_row(s, win, "sf_set_occupancy.count", tl_sock_name[sk], inst, cls, 1,
                            (double)hist[n], 1, "count", "");
                }
                add_row(s, win, "sf_sets_full.count", tl_sock_name[sk], inst, "", 1,
                        (double)hist[cap], 1, "count", "");
                s_full += hist[cap]; s_empty += hist[0]; s_sets += c->sf_sets;
            }
            add_row(s, win, "sf_sets_full.count", tl_sock_name[sk], "", "", 1, (double)s_full, 1, "count", "");
            add_row(s, win, "sf_sets_empty.count", tl_sock_name[sk], "", "", 1, (double)s_empty, 1, "count", "");
            add_row(s, win, "sf_sets.count", tl_sock_name[sk], "", "", 1, (double)s_sets, 1, "count", "");
        }
    }
    /* parked allocations: a peak only (ds s5.1) */
    {
        uint64_t t_peak = 0, t_n = 0;
        for (int sk = 0; sk < TL_SOCK_N; sk++) {
            if (h->n_cha[sk] <= 0) continue;
            uint64_t s_peak = 0, s_n = 0;
            for (int i = 0; i < h->n_cha[sk]; i++) {
                char inst[48];
                snprintf(inst, sizeof inst, "cha%d", i);
                uint64_t v = h->cha[sk][i].sfs.pending_peak;
                add_row(s, win, "sf_pending_alloc.peak", tl_sock_name[sk], inst, "", 1, (double)v, 1, "entries", "");
                s_peak = v > s_peak ? v : s_peak; s_n++;
            }
            if (s_n == 1) add_row(s, win, "sf_pending_alloc.peak", tl_sock_name[sk], "", "", 1, (double)s_peak, 1, "entries", "");
            else          add_row(s, win, "sf_pending_alloc.peak", tl_sock_name[sk], "", "", 0, 0, 1, "entries", "peak_not_synchronous");
            t_peak = s_peak > t_peak ? s_peak : t_peak; t_n += s_n;
        }
        if (t_n == 1) add_row(s, win, "sf_pending_alloc.peak", "all", "", "", 1, (double)t_peak, 1, "entries", "");
        else          add_row(s, win, "sf_pending_alloc.peak", "all", "", "", 0, 0, 1, "entries", "peak_not_synchronous");
    }
}

/* ------------------------------------------------------------------ FIFOs */

typedef struct { tl_fifo_t *f; int sock; const char *group; } tl_fref_t;

static const char *fifo_group_of_id(const char *id)
{
    const char *slash = strrchr(id, '/');
    return slash ? slash + 1 : id;
}

/* Every live FIFO of the host, in a fixed order: CHA FIFOs then iMC FIFOs, by
 * socket.  A zero-length id means the profile declared no such queue. */
static int collect_fifos(tl_host_t *h, tl_fref_t **out)
{
    int n = 0;
    for (int sk = 0; sk < TL_SOCK_N; sk++) {
        for (int i = 0; i < h->n_cha[sk]; i++) n += h->cha[sk][i].n_fifo;
        n += h->n_imc[sk] * 2;
    }
    if (n <= 0) { *out = NULL; return 0; }
    tl_fref_t *a = (tl_fref_t *)calloc((size_t)n, sizeof *a);
    if (!a) { *out = NULL; return 0; }
    int k = 0;
    for (int sk = 0; sk < TL_SOCK_N; sk++) {
        for (int i = 0; i < h->n_cha[sk]; i++) {
            tl_cha_t *c = &h->cha[sk][i];
            for (int f = 0; f < c->n_fifo; f++) {
                if (!c->fifo[f].id[0]) continue;
                a[k].f = &c->fifo[f]; a[k].sock = sk; a[k].group = c->fifo_group[f]; k++;
            }
        }
        for (int i = 0; i < h->n_imc[sk]; i++) {
            tl_imc_t *m = &h->imc[sk][i];
            if (m->rd.id[0]) { a[k].f = &m->rd; a[k].sock = sk; a[k].group = fifo_group_of_id(m->rd.id); k++; }
            /* a shared read/write port is ONE FIFO: never report it twice */
            if (!m->shared && m->wr.id[0]) { a[k].f = &m->wr; a[k].sock = sk; a[k].group = fifo_group_of_id(m->wr.id); k++; }
        }
    }
    *out = a;
    return k;
}

static void emit_fifo(tl_stats_t *s, int win, uint64_t issued, tl_tick_t dur)
{
    tl_fref_t *fr = NULL;
    int n = collect_fifos(s->host, &fr);
    if (!n) { free(fr); return; }

    /* aggregate accumulators: [socket] and [TL_SOCK_N] = all */
    uint64_t arr[TL_SOCK_N + 1] = { 0, 0, 0 }, enq[TL_SOCK_N + 1] = { 0, 0, 0 };
    uint64_t deq[TL_SOCK_N + 1] = { 0, 0, 0 }, cmp[TL_SOCK_N + 1] = { 0, 0, 0 };
    uint64_t dend[TL_SOCK_N + 1] = { 0, 0, 0 }, dpeak[TL_SOCK_N + 1] = { 0, 0, 0 };
    uint64_t nfifo[TL_SOCK_N + 1] = { 0, 0, 0 };
    double   adep[TL_SOCK_N + 1] = { 0, 0, 0 }, ainf[TL_SOCK_N + 1] = { 0, 0, 0 };
    double   wenq[TL_SOCK_N + 1] = { 0, 0, 0 }, wfif[TL_SOCK_N + 1] = { 0, 0, 0 };

    for (int i = 0; i < n; i++) {
        tl_fifo_t *f = fr[i].f;
        int sk = fr[i].sock;
        const char *sn = tl_sock_name[sk];
        const char *id = f->id;
        uint64_t d_end = tl_fifo_depth_now(f);
        double a_dep = i128_d(f->area_depth), a_inf = i128_d(f->area_inflight);
        double w_enq = i128_d(f->sum_enq_wait), w_fif = i128_d(f->sum_fifo_wait);

        add_count(s, win, TL_NO_BLK, "fifo_arrivals",   sn, id, "", f->arrivals,   "count", issued);
        add_count(s, win, TL_NO_BLK, "fifo_enqueues",   sn, id, "", f->enqueues,   "count", issued);
        add_count(s, win, TL_NO_BLK, "fifo_dequeues",   sn, id, "", f->dequeues,   "count", issued);
        add_count(s, win, TL_NO_BLK, "fifo_completions", sn, id, "", f->completions, "count", issued);
        if (dur) {
            add_row(s, win, "fifo_depth.mean",    sn, id, "", 1, a_dep / (double)dur, 0, "entries", "");
            add_row(s, win, "fifo_inflight.mean", sn, id, "", 1, a_inf / (double)dur, 0, "entries", "");
        } else {
            add_row(s, win, "fifo_depth.mean",    sn, id, "", 0, 0, 0, "entries", "no_sample");
            add_row(s, win, "fifo_inflight.mean", sn, id, "", 0, 0, 0, "entries", "no_sample");
        }
        add_row(s, win, "fifo_depth.peak", sn, id, "", 1, (double)f->peak_depth, 1, "entries", "");
        add_row(s, win, "fifo_depth.end",  sn, id, "", 1, (double)d_end, 1, "entries", "");
        if (f->arrivals) {
            add_row(s, win, "fifo_enq_wait.mean", sn, id, "", 1, tick_ns(w_enq / (double)f->arrivals), 0, "ns", "");
            add_row(s, win, "fifo_wait.mean",     sn, id, "", 1, tick_ns(w_fif / (double)f->arrivals), 0, "ns", "");
        } else {
            add_row(s, win, "fifo_enq_wait.mean", sn, id, "", 0, 0, 0, "ns", "no_sample");
            add_row(s, win, "fifo_wait.mean",     sn, id, "", 0, 0, 0, "ns", "no_sample");
        }
        int slots[2] = { sk, TL_SOCK_N };
        for (int q = 0; q < 2; q++) {
            int a = slots[q];
            arr[a] += f->arrivals; enq[a] += f->enqueues; deq[a] += f->dequeues; cmp[a] += f->completions;
            dend[a] += d_end; adep[a] += a_dep; ainf[a] += a_inf;
            wenq[a] += w_enq; wfif[a] += w_fif; nfifo[a]++;
            if (f->peak_depth > dpeak[a]) dpeak[a] = f->peak_depth;
        }
    }
    /* Aggregates are honest sums or ARRIVAL-WEIGHTED means, never means of
     * means; the peak is the one quantity a sum would fake (see the file head). */
    for (int a = 0; a <= TL_SOCK_N; a++) {
        if (!nfifo[a]) continue;
        const char *sn = a == TL_SOCK_N ? "all" : tl_sock_name[a];
        add_count(s, win, TL_NO_BLK, "fifo_arrivals",    sn, "", "", arr[a], "count", issued);
        add_count(s, win, TL_NO_BLK, "fifo_enqueues",    sn, "", "", enq[a], "count", issued);
        add_count(s, win, TL_NO_BLK, "fifo_dequeues",    sn, "", "", deq[a], "count", issued);
        add_count(s, win, TL_NO_BLK, "fifo_completions", sn, "", "", cmp[a], "count", issued);
        if (dur) {
            add_row(s, win, "fifo_depth.mean",    sn, "", "", 1, adep[a] / (double)dur, 0, "entries", "");
            add_row(s, win, "fifo_inflight.mean", sn, "", "", 1, ainf[a] / (double)dur, 0, "entries", "");
        } else {
            add_row(s, win, "fifo_depth.mean",    sn, "", "", 0, 0, 0, "entries", "no_sample");
            add_row(s, win, "fifo_inflight.mean", sn, "", "", 0, 0, 0, "entries", "no_sample");
        }
        if (nfifo[a] == 1) add_row(s, win, "fifo_depth.peak", sn, "", "", 1, (double)dpeak[a], 1, "entries", "");
        else               add_row(s, win, "fifo_depth.peak", sn, "", "", 0, 0, 1, "entries", "peak_not_synchronous");
        add_row(s, win, "fifo_depth.end", sn, "", "", 1, (double)dend[a], 1, "entries", "");
        if (arr[a]) {
            add_row(s, win, "fifo_enq_wait.mean", sn, "", "", 1, tick_ns(wenq[a] / (double)arr[a]), 0, "ns", "");
            add_row(s, win, "fifo_wait.mean",     sn, "", "", 1, tick_ns(wfif[a] / (double)arr[a]), 0, "ns", "");
        } else {
            add_row(s, win, "fifo_enq_wait.mean", sn, "", "", 0, 0, 0, "ns", "no_sample");
            add_row(s, win, "fifo_wait.mean",     sn, "", "", 0, 0, 0, "ns", "no_sample");
        }
    }
    free(fr);
}

static void emit_access_latency(tl_stats_t *s, int win)
{
    for (int c = 0; c < TL_ACC_N; c++) {
        const tl_acc_t *a = &s->acc[c];
        const char *cls = ACC_CLASS[c];
        add_row(s, win, "access_latency.n", "na", "", cls, 1, (double)a->n, 1, "count", "");
        if (a->n) {
            add_row(s, win, "access_latency.mean", "na", "", cls, 1,
                    tick_ns(i128_d(a->sum) / (double)a->n), 0, "ns", "");
            add_row(s, win, "access_latency.p95", "na", "", cls, 1,
                    lat_p95_ns(a->hist, TL_LAT_BINS, a->n, 0), 0, "ns", "");
        } else {
            add_row(s, win, "access_latency.mean", "na", "", cls, 0, 0, 0, "ns", "no_sample");
            add_row(s, win, "access_latency.p95",  "na", "", cls, 0, 0, 0, "ns", "no_sample");
        }
    }
}

static void emit_window(tl_stats_t *s, int win, tl_tick_t now, uint64_t issued)
{
    tl_tick_t t0 = s->t0;
    tl_tick_t elapsed = now > t0 ? now - t0 : 0;
    tl_tick_t issue_end = (win == TL_WIN_ISSUE) ? now
                        : (s->win_have[TL_WIN_ISSUE] ? s->win_now[TL_WIN_ISSUE] : now);
    tl_tick_t issue_ticks = issue_end > t0 ? issue_end - t0 : 0;
    tl_tick_t drain_ticks = (win == TL_WIN_ISSUE) ? 0 : (now > issue_end ? now - issue_end : 0);

    add_row(s, win, "issue_duration", "na", "", "", 1, tl_ticks_to_ns(issue_ticks), 0, "ns", "");
    /* In the `issue` window the drain has not started: its duration is not
     * known yet, and ds s5.3 gate 10 forbids writing an unknown as zero. */
    if (win == TL_WIN_ISSUE)
        add_row(s, win, "drain_duration", "na", "", "", 0, 0.0, 0, "ns", "no_sample");
    else
        add_row(s, win, "drain_duration", "na", "", "", 1, tl_ticks_to_ns(drain_ticks), 0, "ns", "");

    double sec = tl_ticks_to_ns(elapsed) / 1e9;
    uint64_t completed = ctr_total(s, "completed_accesses");
    if (sec > 0.0) {
        add_row(s, win, "issued_accesses.rate",    "na", "", "", 1, (double)issued    / sec, 0, "count/s", "");
        add_row(s, win, "completed_accesses.rate", "na", "", "", 1, (double)completed / sec, 0, "count/s", "");
    } else {
        add_row(s, win, "issued_accesses.rate",    "na", "", "", 0, 0, 0, "count/s", "no_sample");
        add_row(s, win, "completed_accesses.rate", "na", "", "", 0, 0, 0, "count/s", "no_sample");
    }
    add_row(s, win, "unfinished_accesses.end", "na", "", "", 1, (double)s->unfin_acc[win], 1, "count", "");
    add_row(s, win, "unfinished_txns.end",     "na", "", "", 1, (double)s->unfin_txn[win], 1, "count", "");
    /* ds s5.1 wants the backlog SLOPE over a tail sub-window ("末尾 10 % 子窗口
     * 的 fifo_depth 斜率").  That needs a synchronous depth series sampled
     * during the run; the host keeps only the integral, the peak and the end
     * depth, so the row is reported as unmeasured.  A whole-window average
     * would read as a steady state on a queue that is still growing, which is
     * exactly the claim ds s5.1 forbids. */
    add_row(s, win, "backlog_growth_per_cycle", "na", "", "", 0, 0.0, 0,
            "count/uncore_cycle", "no_depth_series");
}

/* --------------------------------------------------------------- snapshot */

void tl_stats_snapshot(tl_stats_t *s, tl_win_t w, tl_tick_t now)
{
    if (!s || (int)w < 0 || (int)w >= TL_WIN_N) return;
    if (s->host) tl_host_advance(s->host, now);
    s->win_now[w] = now; s->win_have[w] = 1;

    uint64_t issued = ctr_total(s, "issued_accesses");
    tl_tick_t dur = now > s->t0 ? now - s->t0 : 0;

    emit_engine(s, (int)w, issued);
    if (s->host) {
        emit_host_counts(s, (int)w, issued);
        emit_tor(s, (int)w, issued, dur);
        emit_sf_integrals(s, (int)w, dur);
        emit_fifo(s, (int)w, issued, dur);
    }
    emit_access_latency(s, (int)w);
    emit_window(s, (int)w, now, issued);
}

void tl_stats_note_unfinished(tl_stats_t *s, tl_win_t w, uint64_t accesses, uint64_t txns)
{
    if (!s || (int)w < 0 || (int)w >= TL_WIN_N) return;
    s->unfin_acc[w] = accesses; s->unfin_txn[w] = txns;
    /* the row may already exist: this call can land either side of the snapshot */
    for (size_t i = 0; i < s->n_row; i++) {
        tl_row_t *r = &s->row[i];
        if (r->win != (int)w) continue;
        if (!strcmp(r->metric, "unfinished_accesses.end")) { r->have = 1; r->value = (double)accesses; }
        else if (!strcmp(r->metric, "unfinished_txns.end")) { r->have = 1; r->value = (double)txns; }
    }
}

/* ------------------------------------------------------------------ write */

/* No CSV field may carry a comma (ds s7.3: the schema is positional). */
static void csv_clean(char *dst, size_t n, const char *src)
{
    size_t i = 0;
    for (; src && src[i] && i + 1 < n; i++)
        dst[i] = (src[i] == ',' || src[i] == '\n' || src[i] == '\r') ? ';' : src[i];
    dst[i] = 0;
}

/* A row that depends on the simulated TIMELINE cannot be trusted once any
 * module's service latency is `unknown` (ds s3.9 / gate 8).  The test is the
 * UNIT, not the name: a time, a time-average, a time-integral and a rate are
 * all invalid, and so is every `.end` row -- what is still resident at the
 * window edge is a function of the timeline, not of the event count.  Event
 * COUNTS (`count`, `count/Maccess`, `bytes`) are latency-independent and stay
 * valid; so does `access_latency.n`, which is a sample count, not a time. */
static int latency_derived(const char *m, const char *unit)
{
    size_t n = strlen(m);
    if (n >= 4 && !strcmp(m + n - 4, ".end")) return 1;
    if (!strcmp(unit, "count") || !strcmp(unit, "count/Maccess") || !strcmp(unit, "bytes"))
        return 0;
    return 1;
}

int tl_stats_write(tl_stats_t *s, plat_report_t *rep, const char *run_id,
                   const char *workload_id, const char *roi_id)
{
    if (!s) return -1;
    if (s->n_unknown) {
        char g[80];
        snprintf(g, sizeof g, "unknown_latency:%s", s->unknown[0]);
        for (size_t i = 0; i < s->n_row; i++)
            if (latency_derived(s->row[i].metric, s->row[i].unit)) {
                s->row[i].have = 0; s->row[i].value = 0.0;
                snprintf(s->row[i].gate, sizeof s->row[i].gate, "%s", g);
            }
    }
    plat_report_csv_header(rep,
        "schema_version,run_id,workload_id,roi_id,policy,device_cache_bytes,issue_clock,"
        "issue_rate_num,issue_rate_den,issue_rate_unit,uncore_clock_hz,home,window,socket,"
        "instance,txn_class,metric,value,unit,evidence,gate_flags");

    const struct tl_cfg *c = s->cfg;
    int pol = c && (int)c->policy >= 0 && (int)c->policy < 3 ? (int)c->policy : 0;
    int home = c && (c->home == TL_SOCK_LS || c->home == TL_SOCK_RS) ? (int)c->home : (int)TL_SOCK_LS;
    const char *iclk = (c && c->issue_clock_instruction) ? "instruction" : "memory_access";
    const char *iunit = (c && c->issue_clock_instruction) ? "instruction/s" : "access/s";
    unsigned long long dcb = c ? (unsigned long long)c->device_cache_bytes : 0ULL;
    unsigned long long rnum = c ? (unsigned long long)c->rate_num : 0ULL;
    unsigned long long rden = c ? (unsigned long long)c->rate_den : 1ULL;

    char rid[128], wid[128], oid[128];
    csv_clean(rid, sizeof rid, run_id ? run_id : "");
    csv_clean(wid, sizeof wid, workload_id ? workload_id : "");
    csv_clean(oid, sizeof oid, roi_id ? roi_id : "");

    char pre[512];
    snprintf(pre, sizeof pre, "1,%s,%s,%s,%s,%llu,%s,%llu,%llu,%s,%llu,%s",
             rid, wid, oid, tl_policy_name[pol], dcb, iclk, rnum, rden, iunit,
             (unsigned long long)TL_UNCORE_HZ, tl_sock_name[home]);

    for (size_t i = 0; i < s->n_row; i++) {
        const tl_row_t *r = &s->row[i];
        char inst[64], cls[32], met[64], gate[96], val[40];
        csv_clean(inst, sizeof inst, r->instance);
        /* the class comes from the engine's own call, so it is the one field
         * a caller could put a comma in -- it is positional like every other */
        csv_clean(cls,  sizeof cls,  r->txn_class);
        csv_clean(met,  sizeof met,  r->metric);
        csv_clean(gate, sizeof gate, r->gate);
        if (!r->have) val[0] = 0;
        else if (r->is_int) snprintf(val, sizeof val, "%.0f", r->value);
        else snprintf(val, sizeof val, "%.17g", r->value);
        plat_report_csv_row(rep, "%s,%s,%s,%s,%s,%s,%s,%s,model,%s",
                            pre, tl_win_name[r->win], r->sock, inst, cls,
                            met, val, r->unit, gate);
    }
    return 0;
}

/* ------------------------------------------------------------------ gates */

static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; s && *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { fputc('\\', f); fputc(ch, f); }
        else if (ch < 0x20) fprintf(f, "\\u%04x", ch);
        else fputc(ch, f);
    }
    fputc('"', f);
}

typedef struct { int pass; char detail[192]; } tl_gate_t;

static void gate_set(tl_gate_t *g, int pass, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void gate_set(tl_gate_t *g, int pass, const char *fmt, ...)
{
    va_list ap;
    g->pass = pass;
    va_start(ap, fmt);
    vsnprintf(g->detail, sizeof g->detail, fmt, ap);
    va_end(ap);
}

int tl_stats_write_gates(tl_stats_t *s, plat_report_t *rep, int engine_complete,
                         const char *selfcheck_why)
{
    if (!s) return -1;
    static const char *const NAME[12] = { "",
        "trace_integrity", "equal_work", "fifo_contract", "conservation",
        "time_and_causality", "cache_tracking", "area_identity", "profile_traceability",
        "low_rate_anchor", "output_reporting", "architecture_and_clocks" };
    tl_gate_t g[12];
    for (int i = 0; i < 12; i++) { g[i].pass = -1; g[i].detail[0] = 0; }

    const char *why = (selfcheck_why && *selfcheck_why) ? selfcheck_why : NULL;
    tl_host_t *h = s->host;
    int dw = s->win_have[TL_WIN_ISSUE_DRAIN] ? TL_WIN_ISSUE_DRAIN : TL_WIN_ISSUE;
    uint64_t issued = tl_stats_count(s, (tl_win_t)dw, "issued_accesses");
    uint64_t completed = tl_stats_count(s, (tl_win_t)dw, "completed_accesses");

    /* 1 — trace integrity: the loader owns it (tl_stats_set_trace_gate) */
    if (s->trace_gate1 == 1)      gate_set(&g[1], 1, "%s", s->trace_gate1_detail[0] ? s->trace_gate1_detail : "tlt v1 directory verified against plugin_counts.kv");
    else if (s->trace_gate1 == 0) gate_set(&g[1], 0, "%s", s->trace_gate1_detail);
    else                          gate_set(&g[1], -1, "synthetic trace: no file to verify (raw/trace_manifest.json)");

    /* 2 — equal work: same issue schedule, same access count */
    if (!engine_complete && why)
        gate_set(&g[2], 0, "the run did not finish: %s", why);
    else if (!engine_complete)
        gate_set(&g[2], 0, "the run is incomplete (an operation cap was hit), so the issue schedule was truncated");
    else if (issued != s->n_access_issued)
        gate_set(&g[2], 0, "issued_accesses=%llu but %llu accesses were handed to the stats module",
                 (unsigned long long)issued, (unsigned long long)s->n_access_issued);
    else
        gate_set(&g[2], 1, "%llu accesses issued on the trace's own schedule; no downstream wait reduced it",
                 (unsigned long long)issued);

    /* 3 — FIFO contract: arrivals == enqueues == dequeues == completions */
    if (!h) gate_set(&g[3], -1, "no host is bound");
    else {
        tl_fref_t *fr = NULL;
        int n = collect_fifos(h, &fr), bad = 0;
        char first[96]; first[0] = 0;
        for (int i = 0; i < n; i++) {
            const tl_fifo_t *f = fr[i].f;
            if (f->arrivals != f->enqueues || f->enqueues != f->dequeues || f->dequeues != f->completions) {
                if (!bad) snprintf(first, sizeof first, "%s arr=%llu enq=%llu deq=%llu cmp=%llu", f->id,
                                   (unsigned long long)f->arrivals, (unsigned long long)f->enqueues,
                                   (unsigned long long)f->dequeues, (unsigned long long)f->completions);
                bad++;
            }
        }
        if (bad) gate_set(&g[3], 0, "%d of %d FIFOs are not balanced; first: %s", bad, n, first);
        else     gate_set(&g[3], 1, "all %d FIFOs: arrivals == enqueues == dequeues == completions", n);
        free(fr);
    }

    /* 4 — conservation at the end of the drain.  It is a statement ABOUT the
     * drained state: with no issue_drain snapshot there is nothing to judge,
     * and reading the issue window instead would pass a run that never ran. */
    if (!h) gate_set(&g[4], -1, "no host is bound");
    else if (dw != TL_WIN_ISSUE_DRAIN) gate_set(&g[4], -1, "the issue_drain window was never snapshotted");
    else {
        char detail[192]; detail[0] = 0;
        if (issued != completed)
            snprintf(detail, sizeof detail, "issued=%llu != completed=%llu",
                     (unsigned long long)issued, (unsigned long long)completed);
        if (!detail[0])
            for (int sk = 0; sk < TL_SOCK_N && !detail[0]; sk++)
                for (int i = 0; i < h->n_cha[sk] && !detail[0]; i++)
                    for (int k = 0; k < TL_TORCLASS_N && !detail[0]; k++)
                        if (h->cha[sk][i].tor[k].live)
                            snprintf(detail, sizeof detail, "%s/cha%d TOR %s still holds %llu entries",
                                     tl_sock_name[sk], i, tl_torclass_name[k],
                                     (unsigned long long)h->cha[sk][i].tor[k].live);
        if (!detail[0]) {
            tl_fref_t *fr = NULL;
            int n = collect_fifos(h, &fr);
            for (int i = 0; i < n && !detail[0]; i++)
                if (tl_fifo_depth_now(fr[i].f) || fr[i].f->inflight)
                    snprintf(detail, sizeof detail, "%s did not drain (depth=%llu inflight=%llu)", fr[i].f->id,
                             (unsigned long long)tl_fifo_depth_now(fr[i].f),
                             (unsigned long long)fr[i].f->inflight);
            free(fr);
        }
        if (!detail[0] && why) snprintf(detail, sizeof detail, "engine self-check: %s", why);
        if (detail[0]) gate_set(&g[4], 0, "%s", detail);
        else gate_set(&g[4], 1, "issued == completed == %llu; every TOR class live=0; every FIFO drained",
                      (unsigned long long)issued);
    }

    /* 5 — causality: the engine's own asserts */
    if (why) gate_set(&g[5], 0, "engine self-check: %s", why);
    else if (!engine_complete) gate_set(&g[5], -1, "the run did not finish, so causality was not fully checked");
    else gate_set(&g[5], 1, "tl_engine_selfcheck found no event out of tick order and no unfinished dependency");

    /* 6 — cache / tracking capacity */
    if (!h) gate_set(&g[6], -1, "no host is bound");
    else {
        char detail[192]; detail[0] = 0;
        uint64_t sets_seen = 0;
        for (int sk = 0; sk < TL_SOCK_N && !detail[0]; sk++)
            for (int i = 0; i < h->n_cha[sk] && !detail[0]; i++) {
                const tl_cha_t *c = &h->cha[sk][i];
                /* ds s5.3 gate 6 is per SET: a CHA-wide bound is satisfied by
                 * any distribution, including one set holding a hundred
                 * entries, and it cannot see a set holding one line twice. */
                for (uint32_t set = 0; set < c->sf_sets && !detail[0]; set++) {
                    sets_seen++;
                    if (tl_sf_set_live(c, set) > c->sf_ways)
                        snprintf(detail, sizeof detail, "%s/cha%d set %u: live+reserved over %u ways",
                                 tl_sock_name[sk], i, set, c->sf_ways);
                    else if (tl_sf_set_duplicate(c, set))
                        snprintf(detail, sizeof detail, "%s/cha%d set %u holds one line twice",
                                 tl_sock_name[sk], i, set);
                }
                            }
        if (!detail[0] && why) snprintf(detail, sizeof detail, "engine self-check: %s", why);
        if (detail[0]) gate_set(&g[6], 0, "%s", detail);
        else gate_set(&g[6], 1, "%llu SF sets checked: none over its ways, none holding a line twice",
                      (unsigned long long)sets_seen);
    }

    /* 7 — area identity: sum(tor_residency) == tor_live.area, drain window */
    if (!h) gate_set(&g[7], -1, "no host is bound");
    else if (dw != TL_WIN_ISSUE_DRAIN) gate_set(&g[7], -1, "the issue_drain window was never snapshotted");
    else {
        char detail[192]; detail[0] = 0;
        for (int sk = 0; sk < TL_SOCK_N && !detail[0]; sk++)
            for (int i = 0; i < h->n_cha[sk] && !detail[0]; i++)
                for (int k = 0; k < TL_TORCLASS_N && !detail[0]; k++) {
                    const tl_tor_stats_t *t = &h->cha[sk][i].tor[k];
                    if (t->sum_residency != t->area)
                        snprintf(detail, sizeof detail, "%s/cha%d %s sum_residency=%.0f != area=%.0f ticks",
                                 tl_sock_name[sk], i, tl_torclass_name[k],
                                 i128_d(t->sum_residency), i128_d(t->area));
                }
        if (detail[0]) gate_set(&g[7], 0, "%s", detail);
        else gate_set(&g[7], 1, "every (CHA, class): sum(tor_residency) == the occupancy integral");
    }

    /* 8, 9, 11 — owned elsewhere */
    gate_set(&g[8],  -1, "filled by the dry run (raw/parameter_sources.json)");
    gate_set(&g[9],  -1, "filled by tests/calibration/tl_anchor_test");
    gate_set(&g[11], -1, "filled by the manifest (tl_sim)");

    /* 10 — output reporting: the latency sample count is the access count.
     * "样本数等于完整 ROI access 数" is likewise a full-drain statement. */
    if (dw != TL_WIN_ISSUE_DRAIN) {
        gate_set(&g[10], -1, "the issue_drain window was never snapshotted");
    } else {
        /* ds s5.3 item 10: the sample count must equal the FULL ROI access
         * count.  Comparing it with completed_accesses instead makes the gate
         * pass on a run that lost accesses, and pass for the same reason it
         * lost them -- the two counters share their increment. */
        uint64_t n_all = s->acc[2].n;
        uint64_t n_rw  = s->acc[TL_OP_R].n + s->acc[TL_OP_W].n;
        if (n_all != issued)
            gate_set(&g[10], 0, "access_latency.n(all)=%llu != issued_accesses=%llu "
                                "(the mean would be over the accesses that finished)",
                     (unsigned long long)n_all, (unsigned long long)issued);
        else if (n_rw != n_all)
            gate_set(&g[10], 0, "read+write samples %llu != all %llu",
                     (unsigned long long)n_rw, (unsigned long long)n_all);
        else
            gate_set(&g[10], 1, "access_latency.n(all)=%llu == issued_accesses, and read+write add up",
                     (unsigned long long)n_all);
    }

    FILE *f = plat_report_raw(rep, "gates.json");
    if (!f) return 0;
    fprintf(f, "[\n");
    for (int i = 1; i <= 11; i++) {
        fprintf(f, "  {\"gate\": %d, \"name\": ", i);
        json_str(f, NAME[i]);
        fprintf(f, ", \"pass\": %s, \"detail\": ", g[i].pass < 0 ? "null" : (g[i].pass ? "true" : "false"));
        json_str(f, g[i].detail);
        fprintf(f, "}%s\n", i == 11 ? "" : ",");
    }
    fprintf(f, "]\n");
    fflush(f);
    return 0;
}

int tl_stats_write_module_counters(tl_stats_t *s, plat_report_t *rep)
{
    if (!s || !s->host) return -1;
    FILE *f = plat_report_raw(rep, "module_counters.csv");
    if (!f) return 0;
    fprintf(f, "socket,instance,queue_group,arrivals,enqueues,dequeues,completions,"
               "depth_peak,depth_end,enq_wait_mean_ns,fifo_wait_mean_ns,inflight_mean\n");
    tl_tick_t dur = s->host->last_t > s->t0 ? s->host->last_t - s->t0 : 0;
    tl_fref_t *fr = NULL;
    int n = collect_fifos(s->host, &fr);
    for (int i = 0; i < n; i++) {
        const tl_fifo_t *q = fr[i].f;
        char id[64], grp[64];
        csv_clean(id, sizeof id, q->id);
        csv_clean(grp, sizeof grp, fr[i].group ? fr[i].group : "");
        double ew = q->arrivals ? tick_ns(i128_d(q->sum_enq_wait) / (double)q->arrivals) : 0.0;
        double fw = q->arrivals ? tick_ns(i128_d(q->sum_fifo_wait) / (double)q->arrivals) : 0.0;
        double im = dur ? i128_d(q->area_inflight) / (double)dur : 0.0;
        fprintf(f, "%s,%s,%s,%llu,%llu,%llu,%llu,%llu,%llu,%.17g,%.17g,%.17g\n",
                tl_sock_name[fr[i].sock], id, grp,
                (unsigned long long)q->arrivals, (unsigned long long)q->enqueues,
                (unsigned long long)q->dequeues, (unsigned long long)q->completions,
                (unsigned long long)q->peak_depth, (unsigned long long)tl_fifo_depth_now(q),
                ew, fw, im);
    }
    free(fr);
    fflush(f);
    return 0;
}

/* -------------------------------------------------------- test accessors */

uint64_t tl_stats_count(const tl_stats_t *s, tl_win_t w, const char *metric)
{
    if (!s || !metric) return 0;
    char m[56];
    if (strchr(metric, '.')) snprintf(m, sizeof m, "%s", metric);
    else snprintf(m, sizeof m, "%s.count", metric);
    for (size_t i = 0; i < s->n_row; i++) {
        const tl_row_t *r = &s->row[i];
        if (r->win != (int)w || r->instance[0] || r->txn_class[0]) continue;
        if (strcmp(r->sock, "all") && strcmp(r->sock, "na")) continue;
        if (!strcmp(r->unit, "count/Maccess")) continue;          /* the twin, not the count */
        if (strcmp(r->metric, m)) continue;
        return r->have ? (uint64_t)(r->value + 0.5) : 0;
    }
    return 0;
}

double tl_stats_access_mean_cycles(const tl_stats_t *s, int op)
{
    if (!s || op < 0 || op > 2) return 0.0;
    const tl_acc_t *a = &s->acc[op];
    if (!a->n) return 0.0;
    return i128_d(a->sum) / (double)a->n / (double)TL_TICKS_PER_CYCLE;
}

uint64_t tl_stats_access_n(const tl_stats_t *s, int op)
{
    if (!s || op < 0 || op > 2) return 0;
    return s->acc[op].n;
}

double tl_stats_tor_mean_cycles(const tl_stats_t *s, tl_sock_t sock, tl_torclass_t k)
{
    if (!s || !s->host || sock >= TL_SOCK_N || k >= TL_TORCLASS_N) return 0.0;
    const tl_host_t *h = s->host;
    double sum = 0.0; uint64_t n = 0;
    for (int i = 0; i < h->n_cha[sock]; i++) {
        sum += i128_d(h->cha[sock][i].tor[k].sum_residency);
        n   += h->cha[sock][i].tor[k].frees;
    }
    if (!n) return 0.0;
    return sum / (double)n / (double)TL_TICKS_PER_CYCLE;
}

uint64_t tl_stats_sf_end_live(const tl_stats_t *s, tl_sock_t sock)
{
    if (!s || sock >= TL_SOCK_N) return 0;
    return s->sf_end[sock];
}

tl_tick_t tl_stats_access_complete_tick(const tl_stats_t *s, uint64_t access_seq)
{
    if (!s || !s->ring) return UINT64_MAX;
    const tl_ringe_t *e = &s->ring[access_seq & (TL_RING_N - 1)];
    return (e->used && e->seq == access_seq) ? e->tick : UINT64_MAX;
}

void tl_stats_set_trace_gate(tl_stats_t *s, int pass, const char *detail)
{
    if (!s) return;
    s->trace_gate1 = pass ? 1 : 0;
    snprintf(s->trace_gate1_detail, sizeof s->trace_gate1_detail, "%s", detail ? detail : "");
}
