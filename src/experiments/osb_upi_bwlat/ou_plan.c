/**
 * File: src/experiments/osb_upi_bwlat/ou_plan.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   Implementation of ou_plan.h. Pure: no root, no FPGA, no counter, no
 *   thread, no allocation beyond the caller's buffers.
 */

#include "ou_plan.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---- names -------------------------------------------------------------- */

static const char *REG_NAME[OU_REG_N]  = { "gdir", "hitme" };
static const char *DIR_NAME[OU_DIR_N]  = { "off", "fwd", "rev", "bidir" };
static const char *PASS_NAME[OU_PASS_N]= { "O", "Q", "C" };
static const char *WIN_NAME[OU_WIN_N]  = { "solo_before", "pressure_only_before",
                                           "loaded", "pressure_only_after",
                                           "solo_after" };

const char *ou_regime_name(ou_regime_t r)
{ return (r >= 0 && r < OU_REG_N) ? REG_NAME[r] : "?"; }
const char *ou_dir_name(ou_dir_t d)
{ return (d >= 0 && d < OU_DIR_N) ? DIR_NAME[d] : "?"; }
const char *ou_pass_name(ou_pass_t p)
{ return (p >= 0 && p < OU_PASS_N) ? PASS_NAME[p] : "?"; }
const char *ou_window_name(ou_window_t w)
{ return (w >= 0 && w < OU_WIN_N) ? WIN_NAME[w] : "?"; }

static int name_of(const char *s, const char *const *tab, int n)
{
    if (!s) return -1;
    for (int i = 0; i < n; i++) if (!strcmp(s, tab[i])) return i;
    return -1;
}
int ou_regime_of(const char *s) { return name_of(s, REG_NAME,  OU_REG_N);  }
int ou_dir_of(const char *s)    { return name_of(s, DIR_NAME,  OU_DIR_N);  }
int ou_pass_of(const char *s)   { return name_of(s, PASS_NAME, OU_PASS_N); }

int ou_dir_has_fwd(ou_dir_t d) { return d == OU_DIR_FWD || d == OU_DIR_BIDIR; }
int ou_dir_has_rev(ou_dir_t d) { return d == OU_DIR_REV || d == OU_DIR_BIDIR; }

/* ---- the rate ladder ---------------------------------------------------- */

int ou_ladder_parse(const char *spec, ou_ladder_t *out, char *why, size_t nwhy)
{
#define BAD(...) do { if (why && nwhy) snprintf(why, nwhy, __VA_ARGS__); \
                      return -1; } while (0)
    if (!spec || !out) BAD("ou_ladder_parse: NULL argument");
    memset(out, 0, sizeof *out);

    char buf[512];
    if (strlen(spec) >= sizeof buf) BAD("rate ladder spec too long");
    snprintf(buf, sizeof buf, "%s", spec);

    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        while (*tok == ' ') tok++;
        if (!*tok) continue;
        if (out->n >= OU_MAX_RATES) BAD("more than %d rate rungs", OU_MAX_RATES);
        ou_rate_t *r = &out->r[out->n];
        memset(r, 0, sizeof *r);

        if (!strcmp(tok, "parked")) {
            snprintf(r->name, sizeof r->name, "parked");
            r->parked = 1; r->frac = 0.0;
        } else if (!strcmp(tok, "unpaced")) {
            snprintf(r->name, sizeof r->name, "unpaced");
            r->unpaced = 1; r->frac = -1.0;
        } else {
            char *end = NULL;
            double f = strtod(tok, &end);
            if (!end || *end || !(f > 0.0) || f > 1.0)
                BAD("rate rung '%s': want parked, unpaced, or a fraction in "
                    "(0,1]", tok);
            snprintf(r->name, sizeof r->name, "%.3f", f);
            r->frac = f;
        }
        /* A REPEATED RUNG IS REFUSED. It would enter every fit twice as if it
         * were two independent measurements of two different x values. */
        for (int i = 0; i < out->n; i++)
            if (!strcmp(out->r[i].name, r->name))
                BAD("rate rung '%s' appears twice", r->name);
        out->n++;
    }
    if (out->n == 0) BAD("empty rate ladder");
    return out->n;
#undef BAD
}

/* ---- the matrix --------------------------------------------------------- */

/* splitmix64: a seeded, reproducible shuffle source. The point is not
 * statistical quality but that the SAME SEED GIVES THE SAME ORDER. */
static uint64_t sm64(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static void shuffle(int *a, int n, uint64_t *s)
{
    for (int i = n - 1; i > 0; i--) {
        int j = (int)(sm64(s) % (uint64_t)(i + 1));
        int t = a[i]; a[i] = a[j]; a[j] = t;
    }
}

static int dup_in(const int *v, int n)
{
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) if (v[i] == v[j]) return 1;
    return 0;
}

int ou_plan_build(const ou_plan_req_t *q, ou_matrix_t *out,
                  char *why, size_t nwhy)
{
#define BAD(...) do { if (why && nwhy) snprintf(why, nwhy, __VA_ARGS__); \
                      return -1; } while (0)
    if (!q || !out) BAD("ou_plan_build: NULL argument");
    memset(out, 0, sizeof *out);

    if (q->ndir < 1 || q->ndir > OU_DIR_N)   BAD("bad direction count %d", q->ndir);
    if (q->nreg < 1 || q->nreg > OU_REG_N)   BAD("bad regime count %d", q->nreg);
    if (q->npass < 1 || q->npass > OU_PASS_N)BAD("bad pass count %d", q->npass);
    if (!q->ladder || q->ladder->n < 1)      BAD("empty rate ladder");
    if (q->reps < 1)                         BAD("reps must be >= 1");

    int tmp[OU_DIR_N];
    for (int i = 0; i < q->ndir; i++) {
        if (q->dirs[i] < 0 || q->dirs[i] >= OU_DIR_N) BAD("bad direction");
        tmp[i] = (int)q->dirs[i];
    }
    if (dup_in(tmp, q->ndir)) BAD("a direction is listed twice");
    for (int i = 0; i < q->nreg; i++) {
        if (q->regimes[i] < 0 || q->regimes[i] >= OU_REG_N) BAD("bad regime");
        tmp[i] = (int)q->regimes[i];
    }
    if (dup_in(tmp, q->nreg)) BAD("a regime is listed twice");
    for (int i = 0; i < q->npass; i++) {
        if (q->passes[i] < 0 || q->passes[i] >= OU_PASS_N) BAD("bad pass");
        tmp[i] = (int)q->passes[i];
    }
    if (dup_in(tmp, q->npass)) BAD("a pass is listed twice");

    /* `off` NEEDS A PARKED RUNG, and it needs exactly that one. If the ladder
     * has no parked rung the off arm has nothing to run, and running it at a
     * fractional rung would be a contradiction in terms. */
    int off_rung = -1;
    for (int i = 0; i < q->ladder->n; i++)
        if (q->ladder->r[i].parked) { off_rung = i; break; }
    for (int i = 0; i < q->ndir; i++)
        if (q->dirs[i] == OU_DIR_OFF && off_rung < 0)
            BAD("direction `off` needs a `parked` rung in the rate ladder");

    int idx = 0;
    for (int rep = 0; rep < q->reps; rep++) {
        /* BALANCED LATIN ORDER over directions: rotate by rep so a monotone
         * drift across the campaign cannot look like a direction effect. */
        for (int dslot = 0; dslot < q->ndir; dslot++) {
            ou_dir_t dir = q->dirs[(dslot + rep) % q->ndir];

            int rr[OU_MAX_RATES], nrr = 0;
            if (dir == OU_DIR_OFF) {
                rr[nrr++] = off_rung;          /* one rung, see above       */
            } else {
                for (int i = 0; i < q->ladder->n; i++) rr[nrr++] = i;
                /* Rate order inside a direction block is shuffled, seeded on
                 * (seed, rep, dir) so the block is reproducible on its own. */
                uint64_t s = q->seed ^ (0x51ull * (uint64_t)(rep + 1))
                                    ^ (0xD1Bull * (uint64_t)(dir + 1));
                shuffle(rr, nrr, &s);
            }

            for (int k = 0; k < nrr; k++) {
                for (int pi = 0; pi < q->npass; pi++) {
                    /* gdir/hitme ADJACENT and sharing everything else: the
                     * headline is their difference. */
                    for (int gi = 0; gi < q->nreg; gi++) {
                        if (idx >= OU_MAX_CELLS) BAD("more than %d cells",
                                                     OU_MAX_CELLS);
                        ou_cell_t *c = &out->c[idx];
                        c->order_idx = idx;
                        c->rep       = rep;
                        c->pass      = q->passes[pi];
                        c->dir       = dir;
                        c->rate      = rr[k];
                        c->regime    = q->regimes[gi];
                        snprintf(c->cell_id, sizeof c->cell_id,
                                 "r%02d.%s.%s.%s.%s", rep, ou_dir_name(dir),
                                 q->ladder->r[rr[k]].name,
                                 ou_pass_name(c->pass),
                                 ou_regime_name(c->regime));
                        idx++;
                    }
                }
            }
        }
    }
    out->n = idx;
    return idx;
#undef BAD
}

int ou_plan_pair_of(const ou_matrix_t *m, int i)
{
    if (!m || i < 0 || i >= m->n) return -1;
    const ou_cell_t *a = &m->c[i];
    for (int j = 0; j < m->n; j++) {
        if (j == i) continue;
        const ou_cell_t *b = &m->c[j];
        if (b->rep == a->rep && b->pass == a->pass && b->dir == a->dir &&
            b->rate == a->rate && b->regime != a->regime)
            return j;
    }
    return -1;
}

/* ---- gates -------------------------------------------------------------- */

static const char *GATE_NAME[OU_G_N] = {
    "topo", "gdir", "hitme", "snoop", "osb_isolation", "press_memory",
    "press_dir", "upi_box", "rate_match", "data", "freq", "pass_match"
};

const char *ou_gate_name(int b)
{ return (b >= 0 && b < OU_G_N) ? GATE_NAME[b] : "?"; }

uint32_t ou_required_gates(ou_regime_t reg, ou_dir_t dir, int parked)
{
    uint32_t g = OU_G_TOPO | OU_G_SNOOP | OU_G_UPI_BOX | OU_G_DATA |
                 OU_G_FREQ | OU_G_PASS_MATCH;

    /* A regime's own construction oracle applies only to that regime: asking
     * a gdir row to hit a HitMe entry it deliberately did not build would
     * fail every gdir row by construction. */
    g |= (reg == OU_REG_HITME) ? OU_G_HITME : OU_G_GDIR;

    /* Pressure gates exist only where pressure exists. A parked rung has no
     * direction to prove, no memory witness to produce and no rate to match --
     * requiring them would reject the very baseline the deltas subtract. */
    if (dir != OU_DIR_OFF && !parked)
        g |= OU_G_OSB_ISOLATION | OU_G_PRESS_MEMORY | OU_G_PRESS_DIR |
             OU_G_RATE_MATCH;
    return g;
}

char *ou_gates_failed_str(uint32_t passed, uint32_t required,
                          char *buf, size_t n)
{
    if (!buf || !n) return buf;
    buf[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < OU_G_N; i++) {
        uint32_t bit = 1u << i;
        if (!(required & bit) || (passed & bit)) continue;
        const char *nm = GATE_NAME[i];
        size_t need = strlen(nm) + (used ? 1u : 0u);
        if (used + need + 1 >= n) break;
        if (used) buf[used++] = ',';
        memcpy(buf + used, nm, strlen(nm));
        used += strlen(nm);
        buf[used] = '\0';
    }
    return buf;
}

char *ou_gate_mask_str(uint32_t passed, uint32_t required, char *buf, size_t n)
{
    if (!buf || !n) return buf;
    int i = 0;
    for (; i < OU_G_N && (size_t)i + 1 < n; i++) {
        uint32_t bit = 1u << i;
        buf[i] = !(required & bit) ? '-' : ((passed & bit) ? '1' : '0');
    }
    buf[i] = '\0';
    return buf;
}

int ou_admitted(uint32_t passed, uint32_t required)
{ return (passed & required) == required; }

/* ---- window arithmetic -------------------------------------------------- */

double ou_net_event(double loaded, double press_a, double press_b,
                    double noise, int *ok)
{
    double sub;
    if (press_a <= OU_NA && press_b <= OU_NA) sub = 0.0;
    else if (press_a <= OU_NA)                sub = press_b;
    else if (press_b <= OU_NA)                sub = press_a;
    else                                      sub = 0.5 * (press_a + press_b);

    double net = loaded - sub;
    if (ok) *ok = (net >= -fabs(noise));
    return net;                       /* NEVER clamped -- see the header */
}

double ou_solo_interp(double before_ns, double after_ns)
{
    int hb = (before_ns >= 0.0), ha = (after_ns >= 0.0);
    if (hb && ha) return 0.5 * (before_ns + after_ns);
    if (hb)       return before_ns;
    if (ha)       return after_ns;
    return -1.0;
}

double ou_exposed_gdir(double dg, double dh, int *ok)
{
    if (dg <= OU_NA || dh <= OU_NA) { if (ok) *ok = 0; return OU_NA; }
    if (ok) *ok = 1;
    return dg - dh;
}

int ou_rate_match(double a, double b, double tol)
{
    if (a < 0.0 || b < 0.0) return 0;
    double m = 0.5 * (a + b);
    if (m <= 0.0) return (a == 0.0 && b == 0.0);
    return fabs(a - b) <= tol * m;
}

/* ---- the bimodal detector ----------------------------------------------- */

int ou_modes(const double *v, size_t n, double sep_k, double min_frac,
             ou_modes_t *out)
{
    if (!v || !out || n < 4) return -1;
    memset(out, 0, sizeof *out);

    /* Prefix sums make Otsu's scan O(n) instead of O(n^2); with tens of
     * thousands of samples per cell that is the difference between a reducer
     * that runs and one that does not. */
    double tot = 0.0, tot2 = 0.0;
    for (size_t i = 0; i < n; i++) { tot += v[i]; tot2 += v[i] * v[i]; }

    double best = -1.0, run = 0.0;
    size_t bk = 0;
    for (size_t k = 1; k < n; k++) {
        run += v[k - 1];
        double w0 = (double)k, w1 = (double)(n - k);
        double m0 = run / w0, m1 = (tot - run) / w1;
        double between = w0 * w1 * (m0 - m1) * (m0 - m1);
        if (between > best) { best = between; bk = k; }
    }
    if (bk == 0 || bk >= n) return -1;

    double s0 = 0.0, s02 = 0.0;
    for (size_t i = 0; i < bk; i++) { s0 += v[i]; s02 += v[i] * v[i]; }
    double s1 = tot - s0, s12 = tot2 - s02;
    double w0 = (double)bk, w1 = (double)(n - bk);
    double m0 = s0 / w0, m1 = s1 / w1;
    double var0 = s02 / w0 - m0 * m0, var1 = s12 / w1 - m1 * m1;
    if (var0 < 0.0) var0 = 0.0;
    if (var1 < 0.0) var1 = 0.0;
    double pooled = sqrt((w0 * var0 + w1 * var1) / (w0 + w1));

    out->mode_lo_ns   = m0;
    out->mode_hi_ns   = m1;
    out->mode_lo_frac = w0 / (w0 + w1);
    out->separation   = (pooled > 0.0) ? (m1 - m0) / pooled : 0.0;

    /* THE EMPTY GAP: how far apart are the two samples straddling the split?
     * For a genuine mixture that distance is most of the mode separation --
     * there is nothing in between. For one population it is the ordinary
     * spacing between neighbouring samples, and it SHRINKS as n grows, which
     * is what makes this criterion the n-robust one. */
    double gap = v[bk] - v[bk - 1];
    out->gap_frac = (m1 > m0) ? gap / (m1 - m0) : 0.0;

    double small = out->mode_lo_frac < 0.5 ? out->mode_lo_frac
                                           : 1.0 - out->mode_lo_frac;
    /* ALL THREE, each ruling out a different false positive -- see the
     * header. Any two of them alone find modes in unimodal data. */
    out->bimodal = (out->separation >= sep_k &&
                    small >= min_frac &&
                    out->gap_frac >= OU_MODE_GAP_FRAC);
    return 0;
}

/* ---- the CSV ------------------------------------------------------------ */

void ou_row_init(ou_row_t *r)
{
    if (!r) return;
    memset(r, 0, sizeof *r);
    double *d[] = {
        &r->solo_before_p50_ns, &r->loaded_p50_ns, &r->solo_after_p50_ns,
        &r->loaded_p25_ns, &r->loaded_p75_ns, &r->loaded_p95_ns,
        &r->delta_latency_ns, &r->mode_lo_ns, &r->mode_hi_ns, &r->mode_lo_frac,
        &r->osb_local_read_per_op, &r->snoops_local_per_op,
        &r->dir_lookup_snp_per_op, &r->hitme_hit_per_op,
        &r->osb_off_pwr_per_op, &r->snoops_bcst_local_per_op,
        &r->snoops_direct_local_per_op,
        &r->fwd_read_gib_s, &r->rev_read_gib_s,
        &r->fwd_data_txl_all_data_s, &r->rev_data_txl_all_data_s,
        &r->fwd_req_txl_non_data_s, &r->rev_req_txl_non_data_s,
        &r->fwd_req_txq_inserts_s, &r->rev_req_txq_inserts_s,
        &r->fwd_req_txq_occ_per_clk, &r->rev_req_txq_occ_per_clk,
        &r->s1_txl0p_frac, &r->s0_txl0p_frac,
        &r->s1_imc_rd_per_press_op, &r->s1_imc_wr_per_press_op,
        &r->s0_imc_rd_per_press_op, &r->s0_imc_wr_per_press_op,
        &r->upi_max_link_share, &r->hot_floor_ns, &r->aperf_mperf,
    };
    for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) *d[i] = OU_NA;
    r->run_id = r->logical_cell_id = r->rate_level = "";
    r->fwd_home_chas = r->rev_home_chas = r->probe_holder_cpus = "";
    r->fwd_reader_cpus = r->rev_reader_cpus = "";
    r->bimodal = 0;
    r->rc = 0;
}

void ou_csv_header(FILE *f) { if (f) fprintf(f, "%s\n", OU_CSV_HEADER); }

/* A double at OU_NA is written as an EMPTY field. "not carried by this pass"
 * and "measured zero" must not collapse into the same token. */
static void D(FILE *f, double v) { if (v <= OU_NA) fputc(',', f);
                                   else fprintf(f, "%.6g,", v); }

/* A STRING FIELD MAY NOT CARRY A COMMA. Half of these columns are LISTS --
 * cpu sets, CHA sets -- and the obvious spelling of a cpu list is
 * "40,41,42", which would silently add two columns to the row and shift
 * every field after it by two. This experiment's list separator is ';', and
 * the writer ENFORCES it rather than trusting each of a dozen call sites to
 * remember. NULL prints as empty. */
static void S(FILE *f, const char *s)
{
    if (s) for (const char *p = s; *p; p++) fputc(*p == ',' ? ';' : *p, f);
    fputc(',', f);
}

void ou_csv_row(FILE *f, const ou_row_t *r)
{
    if (!f || !r) return;
    char mask[OU_G_N + 1];
    ou_gate_mask_str(r->gates_passed, r->gates_required, mask, sizeof mask);

    fprintf(f, "%d,", OU_SCHEMA_VERSION);
    S(f, r->run_id);
    fprintf(f, "%d,%d,%s,", r->rep, r->order_idx, ou_pass_name(r->pass));
    S(f, r->logical_cell_id);
    fprintf(f, "%s,%s,", ou_regime_name(r->regime), ou_dir_name(r->dir));
    S(f, r->rate_level);
    fprintf(f, "%d,%d,", r->home_socket, r->home_cha);
    S(f, r->fwd_home_chas);
    S(f, r->rev_home_chas);
    fprintf(f, "%d,", r->probe_cpu);
    S(f, r->probe_holder_cpus);
    S(f, r->fwd_reader_cpus);
    S(f, r->rev_reader_cpus);
    fprintf(f, "%llu,%llu,%llu,%llu,",
            (unsigned long long)r->probe_ops,
            (unsigned long long)r->pressure_fwd_ops,
            (unsigned long long)r->pressure_rev_ops,
            (unsigned long long)r->window_ns);

    D(f, r->solo_before_p50_ns); D(f, r->loaded_p50_ns);
    D(f, r->solo_after_p50_ns);  D(f, r->loaded_p25_ns);
    D(f, r->loaded_p75_ns);      D(f, r->loaded_p95_ns);
    D(f, r->delta_latency_ns);
    fprintf(f, "%d,", r->bimodal);
    D(f, r->mode_lo_ns); D(f, r->mode_hi_ns); D(f, r->mode_lo_frac);

    D(f, r->osb_local_read_per_op);  D(f, r->snoops_local_per_op);
    D(f, r->dir_lookup_snp_per_op);  D(f, r->hitme_hit_per_op);
    D(f, r->osb_off_pwr_per_op);
    D(f, r->snoops_bcst_local_per_op); D(f, r->snoops_direct_local_per_op);

    D(f, r->fwd_read_gib_s);           D(f, r->rev_read_gib_s);
    D(f, r->fwd_data_txl_all_data_s);  D(f, r->rev_data_txl_all_data_s);
    D(f, r->fwd_req_txl_non_data_s);   D(f, r->rev_req_txl_non_data_s);
    D(f, r->fwd_req_txq_inserts_s);    D(f, r->rev_req_txq_inserts_s);
    D(f, r->fwd_req_txq_occ_per_clk);  D(f, r->rev_req_txq_occ_per_clk);
    D(f, r->s1_txl0p_frac);       D(f, r->s0_txl0p_frac);

    D(f, r->s1_imc_rd_per_press_op); D(f, r->s1_imc_wr_per_press_op);
    D(f, r->s0_imc_rd_per_press_op); D(f, r->s0_imc_wr_per_press_op);

    fprintf(f, "%d,", r->upi_link_count);
    D(f, r->upi_max_link_share);
    D(f, r->hot_floor_ns);
    D(f, r->aperf_mperf);
    fprintf(f, "%llu,%s,%d\n",
            (unsigned long long)r->mismatches, mask, r->rc);
}

int ou_csv_ncol(const char *line)
{
    if (!line) return 0;
    int n = 1;
    for (const char *p = line; *p; p++) if (*p == ',') n++;
    return n;
}
