/**
 * File: src/experiments/rsf_ws_bwlat/rswb_plan.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The pure half of `rsf_ws_bwlat`. Contract and rationale in rswb_plan.h.
 *   Design spec: doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md.
 *
 *   NOTHING HERE TOUCHES HARDWARE, ALLOCATES, OR READS A CLOCK. That is the
 *   property that lets tests/unit/rswb_plan_test.c drive the whole matrix,
 *   every gate and the frozen CSV on a laptop. Keep it that way: if a
 *   function in this file ever needs a file descriptor, it belongs in
 *   rsf_ws_bwlat_probe.c instead.
 */

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "platform/plat_stats.h"

#include "rswb_plan.h"

/* ---- the four paths ----------------------------------------------------- */

static const char *const PATH_ID[RSWB_PATH_N] = {
    "s0_s0dram", "s0_s1dram", "s0_hdm", "s1_hdm"
};
static const char *const PATH_LABEL[RSWB_PATH_N] = {
    "RS->RS DRAM", "RS->LS DRAM", "RS->HDM", "LS->HDM"
};

const char *rswb_path_id(rswb_path_t p)
{
    return (p >= 0 && p < RSWB_PATH_N) ? PATH_ID[p] : "?";
}

const char *rswb_path_label(rswb_path_t p)
{
    return (p >= 0 && p < RSWB_PATH_N) ? PATH_LABEL[p] : "?";
}

int rswb_path_parse(const char *s, rswb_path_t *out)
{
    if (!s || !*s || !out) return -1;
    for (int i = 0; i < RSWB_PATH_N; i++)
        if (!strcasecmp(s, PATH_ID[i])) { *out = (rswb_path_t)i; return 0; }
    return -1;
}

int rswb_path_requester_socket(rswb_path_t p)
{
    return (p == RSWB_PATH_S1_HDM) ? 1 : 0;
}

const char *rswb_path_target_kind(rswb_path_t p)
{
    if (p == RSWB_PATH_S0_HDM || p == RSWB_PATH_S1_HDM) return "hdm";
    if (p == RSWB_PATH_S0_S0DRAM || p == RSWB_PATH_S0_S1DRAM) return "dram";
    return "?";
}

int rswb_path_is_treatment(rswb_path_t p) { return p == RSWB_PATH_S0_HDM; }

/* ---- op / pattern / mode ------------------------------------------------ */

static const char *const OP_NAME[RSWB_OP_N]   = { "read", "write" };
static const char *const PAT_NAME[RSWB_PAT_N] = { "permute", "sequential" };
static const char *const MODE_NAME[RSWB_MODE_N] = {
    "lowrate", "unpaced", "queue", "pilot", "balanced_unpaced", "fixed"
};

#define NAME_OF(tab, n, v) (((v) >= 0 && (v) < (n)) ? (tab)[(v)] : "?")

const char *rswb_op_name(rswb_op_t o)   { return NAME_OF(OP_NAME, RSWB_OP_N, o); }
const char *rswb_pat_name(rswb_pat_t p) { return NAME_OF(PAT_NAME, RSWB_PAT_N, p); }
const char *rswb_mode_name(rswb_mode_t m){ return NAME_OF(MODE_NAME, RSWB_MODE_N, m); }

static int parse_in(const char *s, const char *const *tab, int n, int *out)
{
    if (!s || !*s || !out) return -1;
    for (int i = 0; i < n; i++)
        if (!strcasecmp(s, tab[i])) { *out = i; return 0; }
    return -1;
}

int rswb_op_parse(const char *s, rswb_op_t *out)
{
    int v; if (parse_in(s, OP_NAME, RSWB_OP_N, &v)) return -1;
    *out = (rswb_op_t)v; return 0;
}

int rswb_pat_parse(const char *s, rswb_pat_t *out)
{
    int v; if (parse_in(s, PAT_NAME, RSWB_PAT_N, &v)) return -1;
    *out = (rswb_pat_t)v; return 0;
}

int rswb_mode_parse(const char *s, rswb_mode_t *out)
{
    int v; if (parse_in(s, MODE_NAME, RSWB_MODE_N, &v)) return -1;
    *out = (rswb_mode_t)v; return 0;
}

int rswb_mode_is_unpaced(rswb_mode_t m)
{
    return m == RSWB_MODE_UNPACED || m == RSWB_MODE_BALANCED;
}

int rswb_mode_progress_bounded(rswb_mode_t m)
{
    /* Everything EXCEPT the free-running diagnostic. A pacer bounds progress
     * because every worker is held to the same token rate; the credit bounds
     * it because no worker may outrun the slowest by more than the frozen
     * lead. RSWB_MODE_UNPACED bounds nothing, and that is its purpose. */
    return m != RSWB_MODE_UNPACED;
}

int rswb_mode_needs_sampling(rswb_mode_t m)
{
    /* ds rev 2 §3.5: latency is answered by `lowrate` and by sweep B; the two
     * bandwidth modes run the sampler off so the pool's slowest worker is not
     * also the instrument. `pilot` keeps it -- Phase 0 is where the sampling
     * overhead certificate is taken. `fixed` publishes its latency from the
     * same cell as its bandwidth (spec 2026-09-11 §3.2 item 3), so it samples
     * too -- the cost is blind spot 10 of that spec, not a gate to fix. */
    return m == RSWB_MODE_LOWRATE || m == RSWB_MODE_QUEUE ||
           m == RSWB_MODE_PILOT || m == RSWB_MODE_FIXED;
}

/* ---- ladders ------------------------------------------------------------ */

const int RSWB_WS_MB[RSWB_NWS] = { 1, 2, 4, 8, 12, 14, 16, 18, 20, 22, 24, 28, 32 };
const int RSWB_Q_WS_MB[RSWB_NQ_ANCHOR] = { 12, 20, 28 };

const rswb_qrow_t RSWB_QROW[RSWB_NQROW] = {
    { RSWB_PATH_S0_HDM,    12 },
    { RSWB_PATH_S0_HDM,    20 },
    { RSWB_PATH_S0_HDM,    28 },
    { RSWB_PATH_S0_S0DRAM, 28 },
    { RSWB_PATH_S0_S1DRAM, 28 },
    { RSWB_PATH_S1_HDM,    28 },
};

const double RSWB_TARGET_FRAC[RSWB_NTARGET] = {
    0.05, 0.10, 0.20, 0.35, 0.50, 0.65, 0.80, 0.90, 0.97
};

int rswb_ws_index(int ws_mb)
{
    for (int i = 0; i < RSWB_NWS; i++) if (RSWB_WS_MB[i] == ws_mb) return i;
    return -1;
}

size_t rswb_ws_bytes(int ws_mb)
{
    /* 2^20, never 10^6: the x values must meet the old figures' point for
     * point (ds §2). */
    return rswb_ws_index(ws_mb) < 0 ? 0 : ((size_t)ws_mb << 20);
}

int rswb_ws_reps(int ws_mb, int base_reps, int dense_reps)
{
    /* ds §4.4's dense band, fixed in advance. */
    if (ws_mb >= 14 && ws_mb <= 24 && rswb_ws_index(ws_mb) >= 0)
        return dense_reps;
    return base_reps;
}

int rswb_target_ladder(double ceiling_mops, double *out)
{
    if (!out || !isfinite(ceiling_mops) || ceiling_mops <= 0.0) return -1;
    for (int i = 0; i < RSWB_NTARGET; i++)
        out[i] = RSWB_TARGET_FRAC[i] * ceiling_mops;
    return 0;
}

/* ---- B-relative (2026-08-29 patch §3.1, §3.2) --------------------------- */

const double RSWB_REL_FRAC[RSWB_NRTARGET] = {
    0.05, 0.10, 0.25, 0.50, 0.70, 0.85, 0.95, 1.00, 1.05, 1.15
};

int rswb_relative_ladder(double own_ceiling_mops, double *out)
{
    if (!out || !isfinite(own_ceiling_mops) || own_ceiling_mops <= 0.0)
        return -1;
    for (int i = 0; i < RSWB_NRTARGET; i++)
        out[i] = RSWB_REL_FRAC[i] * own_ceiling_mops;
    return 0;
}

int rswb_ceiling_calibrate(const double *v, int n, int min_n,
                           double iqr_frac_max, rswb_ceiling_t *out)
{
    rswb_ceiling_t r;
    memset(&r, 0, sizeof r);
    r.median = r.q1 = r.q3 = r.iqr = r.iqr_over_median = NAN;
    r.reason = "";

    double s[64];
    int m = 0;
    for (int i = 0; v && i < n && m < (int)(sizeof s / sizeof s[0]); i++)
        if (isfinite(v[i]) && v[i] > 0.0) s[m++] = v[i];
    r.n = m;

    if (m < (min_n > 0 ? min_n : 3)) {
        r.reason = "fewer than min_n admitted calibration cells";
        if (out) *out = r;
        return -1;
    }
    /* L0's percentile, not a tenth private one: plat_dist_dbl() sorts a COPY
     * and reports p25/p50/p75 by plat_stats.c's single rounded-rank rule. The
     * reducer mirrors THAT rule (reduce.py:_pctile_sorted), so the C and the
     * Python compute the identical ceiling from the identical values -- a
     * ceiling that differed between the two would make every
     * `target_fraction` in result.csv unverifiable after the fact. */
    plat_dist_t d;
    plat_dist_dbl(s, (size_t)m, &d);
    r.median = d.p50;
    r.q1     = d.p25;
    r.q3     = d.p75;
    r.iqr    = r.q3 - r.q1;
    r.iqr_over_median = (r.median > 0.0) ? r.iqr / r.median : INFINITY;
    if (!isfinite(r.median) || r.median <= 0.0) {
        r.reason = "calibration median is not a positive rate";
        if (out) *out = r;
        return -1;
    }
    if (!(r.iqr_over_median <= iqr_frac_max)) {
        r.reason = "IQR/median above the calibration ceiling";
        if (out) *out = r;
        return -1;
    }
    r.ok = 1;
    if (out) *out = r;
    return 0;
}

/* ---- shard split -------------------------------------------------------- */

int rswb_shard_split(long total, int nworker, rswb_shard_t *out, int max)
{
    if (!out || total < 0 || nworker <= 0 || nworker > max) return -1;
    const long base = total / nworker;
    const long rem  = total - base * nworker;   /* goes to the LOW ids */
    long at = 0;
    for (int i = 0; i < nworker; i++) {
        out[i].first = at;
        out[i].n     = base + (i < rem ? 1 : 0);
        at += out[i].n;
    }
    return nworker;
}

int rswb_shard_ok(const rswb_shard_t *s, int n, long total)
{
    if (!s || n <= 0 || total < 0) return 0;
    /* Disjoint AND exactly covering. The shards this module produces are
     * ascending and contiguous, so a single forward walk proves both -- and
     * proves it in a way that a HOLE (one shard short by a line) fails, which
     * is the failure mode that would silently shrink the x axis. */
    long at = 0;
    for (int i = 0; i < n; i++) {
        if (s[i].n < 0 || s[i].first != at) return 0;
        at += s[i].n;
    }
    return at == total;
}

size_t rswb_shard_max_bytes(const rswb_shard_t *s, int n)
{
    size_t m = 0;
    if (!s) return 0;
    for (int i = 0; i < n; i++) {
        size_t b = (size_t)(s[i].n > 0 ? s[i].n : 0) * RSWB_LINE;
        if (b > m) m = b;
    }
    return m;
}

int rswb_min_worker_count(size_t max_alloc_bytes, size_t l2_bytes, double frac)
{
    if (!max_alloc_bytes || !l2_bytes || !isfinite(frac) || frac <= 0.0)
        return -1;
    const double budget = frac * (double)l2_bytes;
    if (budget <= 0.0) return -1;
    /* Smallest n with ceil(max_alloc / n) <= budget. The shard split rounds
     * UP for the low ids, so the ceiling is what has to fit. */
    for (int n = 1; n <= RSWB_MAX_WORKERS; n++) {
        const long lines = (long)(max_alloc_bytes / RSWB_LINE);
        const long big   = (lines + n - 1) / n;
        if ((double)big * RSWB_LINE <= budget) return n;
    }
    return -1;
}

/* ---- the affine permutation --------------------------------------------- */

uint64_t rswb_mix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

long rswb_gcd(long a, long b)
{
    if (a < 0) a = -a;
    if (b < 0) b = -b;
    while (b) { long t = a % b; a = b; b = t; }
    return a;
}

long rswb_perm_a(long n, uint64_t seed)
{
    if (n <= 2) return 1;
    /* Bias into [n/4, 3n/4) so the walk does not degenerate into a stride of
     * 1 or 2 -- a small multiplier would put consecutive accesses on adjacent
     * lines and reintroduce the spatial locality ds §3.4 chose permute to
     * avoid. */
    const long lo   = n / 4;
    const long span = n - 2 * lo;
    const long start = lo + (long)(rswb_mix64(seed ^ 0xA1A1A1A1ULL)
                                   % (uint64_t)(span > 0 ? span : 1));
    for (long k = 0; k < n; k++) {
        long c = start + k;
        if (c >= n) c -= n;
        if (c < 1) c = 1;
        if (rswb_gcd(c, n) == 1) return c;
    }
    return 1;   /* unreachable for n >= 1: gcd(1, n) == 1 always */
}

long rswb_perm_b(long n, uint64_t seed)
{
    if (n <= 1) return 0;
    return (long)(rswb_mix64(seed ^ 0xB2B2B2B2ULL) % (uint64_t)n);
}

long rswb_perm_at(long a, long b, long n, long i)
{
    if (n <= 0) return 0;
    /* 64-bit product: a shard can hold ~2^19 lines, so a * i reaches ~2^38 --
     * past a 32-bit product entirely. */
    const unsigned long long un = (unsigned long long)n;
    const unsigned long long ua = (unsigned long long)(a % n);
    const unsigned long long ui = (unsigned long long)(i % n);
    return (long)(((ua * ui) % un + (unsigned long long)(b % n)) % un);
}

int rswb_perm_verify(long a, long b, long n, unsigned char *scratch)
{
    if (n <= 0 || !scratch) return 0;
    if (rswb_gcd(a, n) != 1) return 0;
    const size_t nb = (size_t)((n + 7) / 8);
    memset(scratch, 0, nb);
    for (long i = 0; i < n; i++) {
        const long k = rswb_perm_at(a, b, n, i);
        if (k < 0 || k >= n) return 0;
        const size_t byte = (size_t)(k >> 3);
        const unsigned char bit = (unsigned char)(1u << (k & 7));
        if (scratch[byte] & bit) return 0;      /* a duplicate */
        scratch[byte] |= bit;
    }
    for (long k = 0; k < n; k++)                /* and nothing missing */
        if (!(scratch[k >> 3] & (1u << (k & 7)))) return 0;
    return 1;
}

/* ---- pacing arithmetic -------------------------------------------------- */

double rswb_pace_ticks(double pool_ops_s, int nworker, int batch,
                       double tsc_per_ns)
{
    if (!isfinite(pool_ops_s) || pool_ops_s <= 0.0) return 0.0;
    if (nworker <= 0 || batch <= 0) return 0.0;
    if (!isfinite(tsc_per_ns) || tsc_per_ns <= 0.0) return 0.0;
    /* seconds per token = batch / (pool_ops_s / nworker); ticks = s * 1e9 * tsc_per_ns */
    const double per_worker = pool_ops_s / (double)nworker;
    const double secs = (double)batch / per_worker;
    const double t = secs * 1e9 * tsc_per_ns;
    return isfinite(t) ? t : 0.0;
}

uint64_t rswb_pace_q16(double ticks)
{
    if (!isfinite(ticks) || ticks <= 0.0) return 0;
    const double q = ticks * 65536.0;
    if (q >= 1.8e19) return 0;          /* absurd: read as "no throttle" */
    return (uint64_t)(q + 0.5);
}

/* ---- the write payload codec -------------------------------------------- */

uint64_t rswb_payload(int worker, uint32_t epoch, long idx)
{
    return ((uint64_t)(RSWB_WR_MAGIC & 0xFFFFu) << 48)
         | ((uint64_t)((unsigned)worker & 0xFFu) << 40)
         | ((uint64_t)(epoch & 0xFFFFFFu) << 16)
         | ((uint64_t)((unsigned long)idx & 0xFFFFu));
}

int rswb_payload_ok(uint64_t v, int worker, long idx)
{
    if ((unsigned)((v >> 48) & 0xFFFFu) != (RSWB_WR_MAGIC & 0xFFFFu)) return 0;
    if ((unsigned)((v >> 40) & 0xFFu) != ((unsigned)worker & 0xFFu)) return 0;
    if ((unsigned)(v & 0xFFFFu) != ((unsigned long)idx & 0xFFFFu)) return 0;
    return 1;
}

/* ---- gates -------------------------------------------------------------- */

void rswb_thresh_default(rswb_thresh_t *t)
{
    if (!t) return;
    memset(t, 0, sizeof(*t));
    t->rate_lo            = 0.95;
    t->rate_hi            = 1.05;
    t->rate_bin_cv        = 0.05;
    t->worker_balance     = 1.25;
    t->slow_frac          = 0.50;
    t->steady_rate_rel    = 0.05;
    t->steady_bi_rel      = 0.10;
    t->steady_warm_epochs = 3;
    t->measure_epochs_min = 8;
    t->sample_min         = 8192;
    t->pass_match_rel     = 0.05;
    t->ambient_frac       = 0.20;
    t->turbo_floor_ns     = 26.0;   /* PLAT_CPU_TURBO_FLOOR_NS */
    t->l2_shard_frac      = 0.75;
}

const char *rswb_gate_name(unsigned bit)
{
    switch (bit) {
    case RSWB_G_TOPOLOGY:   return "G_TOPOLOGY";
    case RSWB_G_PAGE:       return "G_PAGE";
    case RSWB_G_DISJOINT:   return "G_DISJOINT";
    case RSWB_G_SHARD:      return "G_SHARD";
    case RSWB_G_COVERAGE:   return "G_COVERAGE";
    case RSWB_G_PREFETCH:   return "G_PREFETCH";
    case RSWB_G_FREQ:       return "G_FREQ";
    case RSWB_G_RESET:      return "G_RESET";
    case RSWB_G_STEADY:     return "G_STEADY";
    case RSWB_G_RATE:       return "G_RATE";
    case RSWB_G_SAMPLE:     return "G_SAMPLE";
    case RSWB_G_PMON:       return "G_PMON";
    case RSWB_G_PASS_MATCH: return "G_PASS_MATCH";
    case RSWB_G_AMBIENT:    return "G_AMBIENT";
    case RSWB_G_RECOVERY:   return "G_RECOVERY";
    case RSWB_G_POOL_SPLIT: return "G_POOL_SPLIT";
    case RSWB_G_QUEUE_RATE: return "G_QUEUE_RATE";
    default:                return "?";
    }
}

const char *rswb_blind_name(unsigned bit)
{
    switch (bit) {
    case RSWB_CB_S0_IPQ:   return "s0_tor_ipq";
    case RSWB_CB_S1_SNOOP: return "s1_snoops_sent";
    case RSWB_CB_SF_EVICT: return "sf_eviction";
    case RSWB_CB_S1_RRQ:   return "s1_rrq";
    case RSWB_CB_S1_WBQ:   return "s1_wbq";
    case RSWB_CB_REJECT:   return "queue_reject";
    default:               return "?";
    }
}

unsigned rswb_gates(const rswb_metrics_t *m, const rswb_thresh_t *t)
{
    unsigned f = 0;
    if (!m || !t) return RSWB_G_ALL;
    f |= m->inherited;

    if (!m->topology_ok) f |= RSWB_G_TOPOLOGY;

    /* G_POOL_SPLIT, ds rev 2 §5.4, AND IT IS A SEPARATE BIT ON PURPOSE.
     *
     * An unbalanced pool did not sweep the socket-aggregate working set
     * uniformly. Rev 1 called that G_TOPOLOGY, on the reasoning that a
     * co-tenant on the worker cores produces exactly this shape. It does --
     * and so does the effect this experiment is trying to MEASURE. The read
     * campaign then rejected 7 of 7 repetitions at 16, 18 and 22 MB and the
     * paper figure carried three gaps where the result was.
     *
     * Two changes, both required to tell the two apart:
     *   - the spread is read with the SAMPLE WORKER EXCLUDED. The sampler
     *     inserts a serialized operation every `sample_period_ops` and is
     *     therefore the pool's slowest worker almost by construction -- and
     *     it sits in the DENOMINATOR of max/min. At 22 MB the raw ratio was
     *     1.27-1.33 against a 1.25 ceiling; that margin is the instrument.
     *   - a `balanced` cell also fails here when a worker's epoch lead
     *     exceeded the credit it publishes under. Such a cell did not run
     *     the workload its `mode` column claims. */
    if (isfinite(m->balance_no_sampler) &&
        m->balance_no_sampler > t->worker_balance)
        f |= RSWB_G_POOL_SPLIT;
    if (m->lead_max > 0 && m->lead_worst > m->lead_max)
        f |= RSWB_G_POOL_SPLIT;

    if (!m->page_ok)     f |= RSWB_G_PAGE;
    if (!m->disjoint_ok) f |= RSWB_G_DISJOINT;
    if (!m->prefetch_ok) f |= RSWB_G_PREFETCH;
    if (!m->reset_ok)    f |= RSWB_G_RESET;
    if (!m->coverage_ok) f |= RSWB_G_COVERAGE;
    if (!m->recovery_ok) f |= RSWB_G_RECOVERY;

    /* G_SHARD is two conditions and the second one is the whole reason
     * worker_count is not a free parameter: a shard bigger than
     * l2_shard_frac * L2 makes the DRAM/LS-HDM controls hit private-cache
     * capacity before anything else, and every path then shows a knee. */
    if (!m->shard_ok) f |= RSWB_G_SHARD;
    if (m->l2_bytes &&
        (double)m->max_shard_bytes > t->l2_shard_frac * (double)m->l2_bytes)
        f |= RSWB_G_SHARD;

    if (!m->freq_ok) f |= RSWB_G_FREQ;
    if (isfinite(m->worst_ramp_ns) && m->worst_ramp_ns > t->turbo_floor_ns)
        f |= RSWB_G_FREQ;

    if (m->warm_epochs < t->steady_warm_epochs) f |= RSWB_G_STEADY;
    if (m->measure_epochs < t->measure_epochs_min) f |= RSWB_G_STEADY;
    if (!isfinite(m->warm_rate_rel) || m->warm_rate_rel > t->steady_rate_rel)
        f |= RSWB_G_STEADY;
    /* BI/op stationarity: a NaN here means the witness was never taken, which
     * is a counter problem (G_AMBIENT / G_PMON), NOT a steadiness failure --
     * so an absent warm_bi_rel does not fail G_STEADY. */
    if (isfinite(m->warm_bi_rel) && m->warm_bi_rel > t->steady_bi_rel)
        f |= RSWB_G_STEADY;

    /* G_RATE. ds §5.4: an unpaced cell has no target to form a ratio against,
     * but its 100 ms bins must still be flat -- otherwise the "achieved" x is
     * one burst and a silence.
     *
     * A `B-relative` cell is judged by G_QUEUE_RATE INSTEAD (2026-08-29 patch
     * §4), never by both: the whole difference between the two bits is what
     * happens at and above the row's own ceiling, and applying G_RATE as well
     * would delete exactly the points G_QUEUE_RATE exists to keep. */
    if (!m->unpaced && !m->queue_relative) {
        if (!isfinite(m->target_mops) || m->target_mops <= 0.0) {
            f |= RSWB_G_RATE;
        } else {
            const double r = m->achieved_mops / m->target_mops;
            if (!isfinite(r) || r < t->rate_lo || r > t->rate_hi)
                f |= RSWB_G_RATE;
        }
    }
    /* G_QUEUE_RATE, patch §4's three conditions, and only condition 3 applies
     * to an unpaced relative cell. */
    if (m->queue_relative && !m->unpaced) {
        if (!isfinite(m->target_mops) || m->target_mops <= 0.0 ||
            !isfinite(m->target_fraction)) {
            f |= RSWB_G_QUEUE_RATE;
        } else {
            const double r = m->achieved_mops / m->target_mops;
            if (!isfinite(r)) {
                f |= RSWB_G_QUEUE_RATE;
            } else if (m->target_fraction < t->rate_lo) {
                /* 1. below the ceiling the pacer must hit its target. */
                if (r < t->rate_lo || r > t->rate_hi) f |= RSWB_G_QUEUE_RATE;
            } else {
                /* 2. at or above the ceiling only OVERSHOOT is a defect.
                 * Undershoot is `load_saturated`, which is a result. */
                if (r > t->rate_hi) f |= RSWB_G_QUEUE_RATE;
            }
        }
    }
    /* ds rev 2 §4.4: judge the UNIFORM-PROGRESS bins. The aggregate's bins are
     * bursty by construction under the credit -- a blocked worker contributes
     * nothing while it waits -- so gating on them rejected the credit-bounded
     * mode for working as designed (measured at 14 MB, 2026-08-29: aggregate
     * CV 0.07-0.19 against a 0.05 ceiling). Falls back to the aggregate when
     * the uniform bins were not taken, so a paced cell is judged exactly as
     * before. */
    {
        const double cv = isfinite(m->uniform_rate_bin_cv)
                        ? m->uniform_rate_bin_cv : m->rate_bin_cv;
        /* Patch §4 condition 3: a missing or bursty bin CV fails a relative
         * cell too, paced or unpaced. The bit differs, the rule does not --
         * "the achieved x was one burst and a silence" is not a rate the
         * ladder can be read against under either arm. */
        if (!isfinite(cv) || cv > t->rate_bin_cv)
            f |= m->queue_relative ? RSWB_G_QUEUE_RATE : RSWB_G_RATE;
    }

    /* G_SAMPLE applies only where the cell is REQUIRED to sample (ds rev 2
     * §3.5). A bandwidth cell runs `sampling=off`, so `sample_count == 0` is
     * the configured state and not a missing measurement. */
    if (m->sampling_required && m->sample_count < t->sample_min)
        f |= RSWB_G_SAMPLE;

    /* G_PMON. "The counters were never opened" is a counter verdict, not a
     * performance verdict -- rswb_perf_admitted() tolerates it. */
    if (!m->pmon_open || !m->delta_ok) f |= RSWB_G_PMON;
    else if (m->clockticks_s0 <= 0.0 || m->clockticks_s1 <= 0.0)
        f |= RSWB_G_PMON;

    if (m->blind & RSWB_CB_ALL) f |= RSWB_G_AMBIENT;

    if (m->pass_rate_rel   > t->pass_match_rel ||
        m->pass_epoch_rel  > t->pass_match_rel ||
        m->pass_core_rel   > t->pass_match_rel ||
        m->pass_uncore_rel > t->pass_match_rel)
        f |= RSWB_G_PASS_MATCH;

    return f & RSWB_G_ALL;
}

int rswb_perf_admitted(unsigned flags)
{
    /* G_POOL_SPLIT joins the tolerated set: a split cell's `raw_aggregate`
     * rate and its latency samples ARE measurements -- of an opportunistic
     * aggregate. What they are not is a uniform sweep, and that is what
     * rswb_uniform_admitted() is for. */
    return (flags & ~(RSWB_G_PMON | RSWB_G_AMBIENT |
                      RSWB_G_POOL_SPLIT)) == 0;
}

int rswb_uniform_admitted(unsigned flags, int progress_bounded)
{
    if (!progress_bounded) return 0;
    return (flags & ~(RSWB_G_PMON | RSWB_G_AMBIENT)) == 0;
}

int rswb_split_admitted(unsigned flags)
{
    /* Only the static and execution gates. G_RATE, G_STEADY, G_SAMPLE,
     * G_PASS_MATCH, G_POOL_SPLIT, G_PMON and G_AMBIENT are all tolerated:
     * the question this verdict answers is "may I read this cell's pool
     * DISTRIBUTION", and a cell that missed its rate band still distributed
     * its work somehow. */
    const unsigned fatal = RSWB_G_TOPOLOGY | RSWB_G_PAGE | RSWB_G_DISJOINT |
                           RSWB_G_SHARD | RSWB_G_COVERAGE | RSWB_G_PREFETCH |
                           RSWB_G_FREQ | RSWB_G_RESET | RSWB_G_RECOVERY;
    return (flags & fatal) == 0;
}

int rswb_counter_admitted(unsigned flags) { return flags == 0; }

int rswb_queue_load_admitted(unsigned flags)
{
    return (flags & RSWB_QUEUE_LOAD_FATAL) == 0;
}

int rswb_load_saturated(const rswb_metrics_t *m, const rswb_thresh_t *t)
{
    if (!m || !t || m->unpaced) return 0;
    if (!isfinite(m->target_fraction) || m->target_fraction < t->rate_lo)
        return 0;
    if (!isfinite(m->target_mops) || m->target_mops <= 0.0) return 0;
    const double r = m->achieved_mops / m->target_mops;
    return (isfinite(r) && r < t->rate_lo) ? 1 : 0;
}

const char *rswb_reject_reason(unsigned flags)
{
    for (unsigned b = 1; b <= RSWB_G_ALL; b <<= 1)
        if (flags & b) return rswb_gate_name(b);
    return "";
}

/* ---- pool distribution and the two bandwidth metrics (ds rev 2 §7) ------ */

double rswb_uniform_progress_ops(const uint64_t *ops, const long *nlines,
                                 int nw, long active_lines)
{
    if (!ops || !nlines || nw <= 0 || active_lines <= 0) return 0.0;

    double lo = -1.0;
    for (int i = 0; i < nw; i++) {
        if (nlines[i] <= 0) return 0.0;      /* a shard with no lines is a
                                              * split bug, not a slow worker */
        const double ep = (double)ops[i] / (double)nlines[i];
        if (lo < 0.0 || ep < lo) lo = ep;
    }
    if (lo < 0.0) return 0.0;
    return lo * (double)active_lines;
}

double rswb_balance_excl(const uint64_t *ops, int nw, int excl)
{
    if (!ops || nw <= 0) return NAN;
    uint64_t lo = 0, hi = 0;
    int n = 0;
    for (int i = 0; i < nw; i++) {
        if (i == excl) continue;
        if (n == 0) { lo = hi = ops[i]; }
        else { if (ops[i] < lo) lo = ops[i]; if (ops[i] > hi) hi = ops[i]; }
        n++;
    }
    if (n < 2 || lo == 0) return NAN;
    return (double)hi / (double)lo;
}

int rswb_worker_rates(const uint64_t *ops, const uint64_t *busy_ns, int nw,
                      uint64_t *out)
{
    if (!ops || !busy_ns || !out || nw <= 0) return -1;
    for (int i = 0; i < nw; i++) {
        /* ops/s, kept integral so the quantiles below can be taken on the
         * exact values with L0's u64 comparator rather than a second
         * hand-rolled double one. */
        out[i] = busy_ns[i] ? (uint64_t)((double)ops[i] * 1e9 /
                                         (double)busy_ns[i]) : 0;
    }
    return 0;
}

uint64_t rswb_split_classify(const uint64_t *rate, int nw, double slow_frac,
                             int *fast, int *slow)
{
    if (fast) *fast = 0;
    if (slow) *slow = 0;
    if (!rate || nw <= 0 || !(slow_frac > 0.0)) return 0;

    /* THE REFERENCE IS THE FASTEST WORKER, NOT THE MEDIAN, and that is a
     * correction rather than a preference.
     *
     * A median reference silently stops working exactly where the split is
     * WORST. Measured 2026-08-29 on the treatment path: at 16 MB eight of
     * twenty-two workers ran at 18 Mop/s against a 494 Mop/s median, and half
     * the median caught all eight. At 18 MB the proportion had flipped -- the
     * median was 21.8 Mop/s and only a couple of survivors were still near
     * 498 -- so half the median was 10.9 and classified NOBODY as slow, on
     * the rung with the largest split in the whole campaign.
     *
     * Against the maximum the question is the one actually being asked: which
     * shards are not keeping up with the shard that is. It gives 0 slow at
     * 14 MB, 8 at 16, 20 at 18 and 0 again at 22 and 24, which is the shape
     * the per-worker rates show.
     *
     * The single-order-statistic sensitivity is deliberate too: `max` is
     * already the numerator of the balance ratio the gate reads, so the
     * classification and the gate cannot disagree about which worker is the
     * reference. */
    uint64_t hi = rate[0];
    for (int i = 1; i < nw; i++) if (rate[i] > hi) hi = rate[i];
    if (!hi) return 0;

    const double cut = slow_frac * (double)hi;
    for (int i = 0; i < nw; i++) {
        if ((double)rate[i] < cut) { if (slow) (*slow)++; }
        else                       { if (fast) (*fast)++; }
    }

    /* The pool median is still what the caller wants back -- it is the
     * distribution's centre and the `worker_rate_p50` column reports it --
     * it is simply not the classification's reference. */
    const double q = 0.5;
    double med = 0.0;
    plat_dist_q_u64(rate, (size_t)nw, &q, &med, 1);   /* L0 owns "percentile" */
    return (uint64_t)med;
}

/* ---- the epoch-lead credit (ds rev 2 §4.4) ------------------------------ */

int rswb_credit_blocked(uint64_t my, uint64_t min, int lead_max)
{
    if (lead_max <= 0) return 0;
    /* Unsigned subtraction only after the ordering test: a worker can read a
     * pool minimum published a moment AFTER its own group counter advanced,
     * so `min > my` is a legal transient and must not wrap into a huge lead. */
    if (my <= min) return 0;
    return (my - min) > (uint64_t)lead_max;
}

uint64_t rswb_group_min(const uint64_t *g, int n)
{
    if (!g || n <= 0) return 0;
    uint64_t lo = g[0];
    for (int i = 1; i < n; i++) if (g[i] < lo) lo = g[i];
    return lo;
}

/* ---- the frozen CSV ----------------------------------------------------- */

void rswb_row_init(rswb_row_t *r)
{
    if (!r) return;
    memset(r, 0, sizeof(*r));
    /* Every numeric column starts as NAN so a caller that does not measure it
     * serialises EMPTY rather than a plausible zero (ds §7). The few that are
     * genuinely integral flags (unpaced, perf_admitted, ...) are set by the
     * caller and are not doubles. */
    /* The struct interleaves pointers, ints and doubles, so the NaN fill is
     * a named list rather than a walk over the object. Adding a numeric
     * column means adding it here too -- the unit test catches the omission
     * by checking that an untouched row serialises every numeric field
     * EMPTY. */
#define NANIT(f) r->f = NAN
    NANIT(ws_bytes); NANIT(ws_display_mb); NANIT(max_alloc_bytes);
    NANIT(max_shard_bytes); NANIT(target_mops);
    NANIT(achieved_mops); NANIT(achieved_line_gbps); NANIT(rate_bin_cv);
    NANIT(measure_ns); NANIT(warm_epochs); NANIT(measure_epochs);
    NANIT(completed_ops); NANIT(partial_epoch_ops); NANIT(sample_count);
    NANIT(sample_p25_ns); NANIT(sample_p50_ns); NANIT(sample_p75_ns);
    NANIT(sample_p95_ns); NANIT(sample_p99_ns); NANIT(sample_mean_ns);
    NANIT(s0_tor_ipq); NANIT(s1_snoops_sent); NANIT(s0_sf_evict);
    NANIT(s1_sf_evict); NANIT(s1_wbq);
    NANIT(s0_ipq_tor_occ); NANIT(s0_ipq_tor_ins);
    NANIT(s0_ipq_rxc_occ); NANIT(s0_ipq_rxc_ins);
    NANIT(s1_rrq_tor_occ); NANIT(s1_rrq_tor_ins);
    NANIT(s0_ipq_tor_ns); NANIT(s0_ipq_rxc_ns); NANIT(s1_rrq_tor_ns);
    NANIT(queue_reject_any); NANIT(queue_retry_any);
    NANIT(core_l1_per_op); NANIT(core_l2_per_op); NANIT(core_l3_per_op);
    NANIT(core_miss_per_op);
    NANIT(ambient_s0_ipq); NANIT(ambient_s1_snoop);
    NANIT(ambient_s1_rrq); NANIT(ambient_s1_wbq);
    NANIT(cell_seq); NANIT(order_idx); NANIT(batch_lines);
    NANIT(sample_period_ops); NANIT(uncore_ratio); NANIT(msr_1a4);
    NANIT(core_khz); NANIT(target_ops_s); NANIT(reference_ceiling_mops);
    NANIT(clockticks_s0); NANIT(clockticks_s1);
    NANIT(work_ns); NANIT(idle_ns);
    NANIT(warm_rate_rel); NANIT(warm_bi_rel); NANIT(ramp_worst_ns);
    NANIT(l2_bytes); NANIT(reset_lines); NANIT(active_base_line);
    NANIT(worker_balance);
    NANIT(raw_aggregate_mops); NANIT(raw_aggregate_line_gbps);
    NANIT(uniform_progress_mops); NANIT(uniform_progress_line_gbps);
    NANIT(worker_rate_min); NANIT(worker_rate_p10); NANIT(worker_rate_p50);
    NANIT(worker_rate_p90); NANIT(worker_rate_max);
    NANIT(fast_worker_count); NANIT(slow_worker_count);
    NANIT(worker_balance_no_sampler);
    NANIT(epoch_group); NANIT(epoch_lead_max); NANIT(lead_worst);
    NANIT(uniform_rate_bin_cv);
    /* schema 4. The three relative-only numerics are EMPTY on every row that
     * is not `B-relative` (patch §6) -- which is what this fill already gives
     * a caller who never sets them. */
    NANIT(own_ceiling_mops); NANIT(target_fraction); NANIT(achieved_fraction);
    NANIT(s0_tor_ipq_per_s);
    /* schema 6: always empty from the probe (see rswb_plan.h). */
    NANIT(fixed_admitted); NANIT(fixed_saturated); NANIT(ceiling_ref_mops);
#undef NANIT
    /* Not a double: an unset `queue_arm` must serialise as the frozen token
     * "na", never as an empty field -- the reducer switches on it. */
    r->queue_arm = "na";
}

/* One double, %.6g, NaN as the EMPTY field. */
static int put_d(char *b, size_t n, size_t at, double v)
{
    if (!isfinite(v)) return snprintf(b + (at < n ? at : n), at < n ? n - at : 0, "%s", "");
    return snprintf(b + (at < n ? at : n), at < n ? n - at : 0, "%.6g", v);
}

int rswb_row_fmt(const rswb_row_t *r, char *buf, size_t n)
{
    if (!r || !buf) return -1;
    size_t at = 0;
    int w;

#define EMIT(...) do {                                                        \
        w = snprintf(buf + (at < n ? at : n), at < n ? n - at : 0,             \
                     __VA_ARGS__);                                            \
        if (w < 0) return -1;                                                 \
        at += (size_t)w;                                                      \
    } while (0)
#define EMIT_D(v) do { w = put_d(buf, n, at, (v)); if (w < 0) return -1;      \
                       at += (size_t)w; } while (0)
#define SEP() EMIT(",")
#define S(x) ((x) ? (x) : "")

    EMIT("%d", RSWB_SCHEMA_VERSION);
    SEP(); EMIT("%s", S(r->run_id));
    SEP(); EMIT("%s", S(r->logical_cell_id));
    SEP(); EMIT("%s", S(r->pass_id));
    SEP(); EMIT("%s", S(r->phase));
    SEP(); EMIT("%s", rswb_mode_name(r->mode));
    SEP(); EMIT("%d", r->rep);
    SEP(); EMIT("%s", rswb_op_name(r->op));
    SEP(); EMIT("%s", rswb_pat_name(r->pattern));
    SEP(); EMIT("%s", rswb_path_id(r->path));
    SEP(); EMIT("%d", r->requester_socket);
    SEP(); EMIT("%s", rswb_path_target_kind(r->path));
    SEP(); EMIT("%d", r->target_node);
    SEP(); EMIT_D(r->ws_bytes);
    SEP(); EMIT_D(r->ws_display_mb);
    SEP(); EMIT_D(r->max_alloc_bytes);
    SEP(); EMIT("%s", S(r->page_policy));
    SEP(); EMIT("%llu", (unsigned long long)r->seed);
    SEP(); EMIT("%llu", (unsigned long long)r->epoch_seed);
    SEP(); EMIT("%d", r->worker_count);
    SEP(); EMIT("%d", r->sample_worker_cpu);
    SEP(); EMIT("%s", S(r->worker_cpus));
    SEP(); EMIT("%d", r->shard_count);
    SEP(); EMIT_D(r->max_shard_bytes);
    SEP(); EMIT_D(r->target_mops);
    SEP(); EMIT("%d", r->unpaced);
    SEP(); EMIT_D(r->achieved_mops);
    SEP(); EMIT_D(r->achieved_line_gbps);
    SEP(); EMIT_D(r->rate_bin_cv);
    SEP(); EMIT_D(r->measure_ns);
    SEP(); EMIT_D(r->warm_epochs);
    SEP(); EMIT_D(r->measure_epochs);
    SEP(); EMIT_D(r->completed_ops);
    SEP(); EMIT_D(r->partial_epoch_ops);
    SEP(); EMIT_D(r->sample_count);
    SEP(); EMIT_D(r->sample_p25_ns);
    SEP(); EMIT_D(r->sample_p50_ns);
    SEP(); EMIT_D(r->sample_p75_ns);
    SEP(); EMIT_D(r->sample_p95_ns);
    SEP(); EMIT_D(r->sample_p99_ns);
    SEP(); EMIT_D(r->sample_mean_ns);
    SEP(); EMIT_D(r->s0_tor_ipq);
    SEP(); EMIT_D(r->s1_snoops_sent);
    SEP(); EMIT_D(r->s0_sf_evict);
    SEP(); EMIT_D(r->s1_sf_evict);
    SEP(); EMIT_D(r->s1_wbq);
    SEP(); EMIT_D(r->s0_ipq_tor_occ);
    SEP(); EMIT_D(r->s0_ipq_tor_ins);
    SEP(); EMIT_D(r->s0_ipq_rxc_occ);
    SEP(); EMIT_D(r->s0_ipq_rxc_ins);
    SEP(); EMIT_D(r->s1_rrq_tor_occ);
    SEP(); EMIT_D(r->s1_rrq_tor_ins);
    SEP(); EMIT_D(r->s0_ipq_tor_ns);
    SEP(); EMIT_D(r->s0_ipq_rxc_ns);
    SEP(); EMIT_D(r->s1_rrq_tor_ns);
    SEP(); EMIT_D(r->queue_reject_any);
    SEP(); EMIT_D(r->queue_retry_any);
    SEP(); EMIT_D(r->core_l1_per_op);
    SEP(); EMIT_D(r->core_l2_per_op);
    SEP(); EMIT_D(r->core_l3_per_op);
    SEP(); EMIT_D(r->core_miss_per_op);
    SEP(); EMIT_D(r->ambient_s0_ipq);
    SEP(); EMIT_D(r->ambient_s1_snoop);
    SEP(); EMIT_D(r->ambient_s1_rrq);
    SEP(); EMIT_D(r->ambient_s1_wbq);
    SEP(); EMIT("0x%x", r->gate_mask);
    SEP(); EMIT("%d", r->perf_admitted);
    SEP(); EMIT("%d", r->counter_admitted);
    SEP(); EMIT("0x%x", r->counter_blind);
    SEP(); EMIT("%s", S(r->reject_reason));
    /* additions */
    SEP(); EMIT("%s", S(r->git_sha));
    SEP(); EMIT("%s", S(r->host_id));
    SEP(); EMIT("%s", S(r->boot_id));
    SEP(); EMIT_D(r->cell_seq);
    SEP(); EMIT_D(r->order_idx);
    SEP(); EMIT_D(r->batch_lines);
    SEP(); EMIT_D(r->sample_period_ops);
    SEP(); EMIT_D(r->uncore_ratio);
    SEP(); EMIT_D(r->msr_1a4);
    SEP(); EMIT_D(r->core_khz);
    SEP(); EMIT_D(r->target_ops_s);
    SEP(); EMIT_D(r->reference_ceiling_mops);
    SEP(); EMIT("%s", S(r->lowrate_source));
    SEP(); EMIT_D(r->clockticks_s0);
    SEP(); EMIT_D(r->clockticks_s1);
    SEP(); EMIT_D(r->work_ns);
    SEP(); EMIT_D(r->idle_ns);
    SEP(); EMIT_D(r->warm_rate_rel);
    SEP(); EMIT_D(r->warm_bi_rel);
    SEP(); EMIT_D(r->ramp_worst_ns);
    SEP(); EMIT_D(r->l2_bytes);
    SEP(); EMIT_D(r->reset_lines);
    SEP(); EMIT_D(r->active_base_line);
    SEP(); EMIT("%d", r->samples_capped);
    SEP(); EMIT_D(r->worker_balance);
    /* --- ds rev 2 §7's tail --- */
    SEP(); EMIT_D(r->raw_aggregate_mops);
    SEP(); EMIT_D(r->raw_aggregate_line_gbps);
    SEP(); EMIT_D(r->uniform_progress_mops);
    SEP(); EMIT_D(r->uniform_progress_line_gbps);
    SEP(); EMIT_D(r->worker_rate_min);
    SEP(); EMIT_D(r->worker_rate_p10);
    SEP(); EMIT_D(r->worker_rate_p50);
    SEP(); EMIT_D(r->worker_rate_p90);
    SEP(); EMIT_D(r->worker_rate_max);
    SEP(); EMIT_D(r->fast_worker_count);
    SEP(); EMIT_D(r->slow_worker_count);
    SEP(); EMIT_D(r->worker_balance_no_sampler);
    SEP(); EMIT("%d", r->uniform_perf_admitted);
    SEP(); EMIT("%d", r->split_admitted);
    SEP(); EMIT("%d", r->pool_split);
    SEP(); EMIT_D(r->epoch_group);
    SEP(); EMIT_D(r->epoch_lead_max);
    SEP(); EMIT_D(r->lead_worst);
    SEP(); EMIT("%d", r->sampling);
    SEP(); EMIT("%d", r->shard_rotate);
    SEP(); EMIT_D(r->uniform_rate_bin_cv);
    /* --- schema 4: the 2026-08-29 queue-load patch §6 --- */
    SEP(); EMIT("%s", r->queue_arm ? r->queue_arm : "na");
    SEP(); EMIT_D(r->own_ceiling_mops);
    SEP(); EMIT_D(r->target_fraction);
    SEP(); EMIT_D(r->achieved_fraction);
    SEP(); EMIT("%d", r->load_saturated);
    SEP(); EMIT("%d", r->queue_load_admitted);
    SEP(); EMIT("%d", r->sample_worker_index);
    SEP(); EMIT_D(r->s0_tor_ipq_per_s);
    /* --- schema 6: the 2026-09-11 fixed-rate rerun §7.2 --- */
    SEP(); EMIT_D(r->fixed_admitted);
    SEP(); EMIT_D(r->fixed_saturated);
    SEP(); EMIT_D(r->ceiling_ref_mops);

#undef S
#undef SEP
#undef EMIT_D
#undef EMIT
    return (int)at;
}

int rswb_csv_count_fields(const char *line)
{
    if (!line) return 0;
    int n = 1;
    for (const char *p = line; *p; p++) if (*p == ',') n++;
    return n;
}

/* ---- cell identity and order -------------------------------------------- */

const char *rswb_cell_id(rswb_op_t o, rswb_path_t p, int ws_mb,
                         rswb_mode_t m, double target_ops_s, int rep,
                         char *buf, size_t n)
{
    if (!buf || !n) return "";
    char rate[32];
    if (!(target_ops_s > 0.0)) snprintf(rate, sizeof rate, "unpaced");
    else snprintf(rate, sizeof rate, "%.4gM", target_ops_s / 1e6);
    snprintf(buf, n, "%s.%s.%dMB.%s.%s.r%d", rswb_op_name(o), rswb_path_id(p),
             ws_mb, rswb_mode_name(m), rate, rep);
    return buf;
}

int rswb_ac_first_is_unpaced(int rep, int ws_idx, uint64_t seed)
{
    /* Alternate WITHIN a rep so `unpaced` is not always second (ds §4.4). The
     * seed mixes so the alternation is not the same phase in every campaign. */
    return (int)((rswb_mix64(seed ^ ((uint64_t)rep << 32) ^ (uint64_t)ws_idx)
                  >> 17) & 1u);
}

int rswb_target_order(int ntarget, int rep, uint64_t seed, int *out, int max)
{
    if (!out || ntarget <= 0 || max < ntarget) return -1;
    /* Even reps ascend, odd reps descend -- balanced, so a monotone thermal
     * drift cannot look like a rate effect. The seed ROTATES the starting
     * point, which keeps every rep a complete permutation of the ladder while
     * making the first-measured rung differ between campaigns. */
    const int rot = (int)(rswb_mix64(seed ^ (uint64_t)rep) % (uint64_t)ntarget);
    for (int i = 0; i < ntarget; i++) {
        const int j = (rep & 1) ? (ntarget - 1 - i) : i;
        out[i] = (j + rot) % ntarget;
    }
    return ntarget;
}

int rswb_relative_order(int nrung, int rep, uint64_t seed, int *out, int max)
{
    if (!out || nrung <= 0 || max < nrung) return -1;
    for (int i = 0; i < nrung; i++) out[i] = i;
    /* A seeded Fisher-Yates, NOT the ascending/descending rotation above.
     * That rotation is a rigid cycle: with the unpaced endpoint appended it
     * would sit either first or last in every rep, and the unpaced endpoint
     * is one of the two points H4-relative reads (patch §3.2, §5). A
     * permutation drawn from (seed, rep) puts it anywhere and is still
     * reproducible from the manifest. */
    uint64_t s = rswb_mix64(seed ^ ((uint64_t)rep << 24) ^ 0x9E3779B97F4A7C15ull);
    for (int i = nrung - 1; i > 0; i--) {
        s = rswb_mix64(s);
        const int j = (int)(s % (uint64_t)(i + 1));
        const int t = out[i]; out[i] = out[j]; out[j] = t;
    }
    return nrung;
}

int rswb_sample_worker_index(int rep, int qrow, int rung, int nworker)
{
    if (nworker <= 0) return -1;
    /* Patch §3.3 verbatim. The three terms are all non-negative by
     * construction, so no negative modulo can appear here; a caller that
     * passes one gets the refusal rather than an out-of-range pool index. */
    if (rep < 0 || qrow < 0 || rung < 0) return -1;
    return (rep + qrow + rung) % nworker;
}

/* ---- PA disjointness ---------------------------------------------------- */

int rswb_pa_disjoint(const uint64_t *a_lo, const uint64_t *a_hi, size_t na,
                     const uint64_t *b_lo, const uint64_t *b_hi, size_t nb)
{
    if (!na || !nb) return 1;
    if (!a_lo || !a_hi || !b_lo || !b_hi) return 0;
    for (size_t i = 0; i < na; i++)
        for (size_t j = 0; j < nb; j++)
            if (a_lo[i] < b_hi[j] && b_lo[j] < a_hi[i]) return 0;
    return 1;
}
