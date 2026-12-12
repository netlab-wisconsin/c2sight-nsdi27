/**
 * File: src/experiments/hitme_s1_batch/hs_plan.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The tables behind hs_plan.h. Pure: no hardware, no privilege, no libc
 *   beyond string/stdio, so tests/unit/hs_plan_test.c can drive all of it.
 */

#include <stdio.h>
#include <string.h>

#include "hs_plan.h"

/* ---- names -------------------------------------------------------------- */

static const char *ACT_NAME[HS_ACT_N] = {
    "alloc", "lookup", "alloc_noentry", "lookup_miss"
};
static const char *PATH_NAME[HS_PATH_N] = { "IntraC", "IntraCD" };
static const char *REL_NAME[HS_REL_N]   = { "same", "diff" };
static const char *WIN_NAME[HS_WIN_N]   = {
    "solo_before", "loaded", "solo_after", "drain"
};
static const char *PASS_NAME[HS_PASS_N] = { "H", "S" };
static const char *ST_NAME[HS_ST_N]     = { "unbuilt", "m_s1", "m_s0" };
static const char *PH_NAME[HS_PH_N]     = { "reset_s1", "alloc_s0", "lookup_s1" };

#define NAME_OF(tab, n, i) (((i) >= 0 && (i) < (n)) ? tab[i] : "?")

const char *hs_act_name(hs_act_t a)   { return NAME_OF(ACT_NAME,  HS_ACT_N,  a); }
const char *hs_path_name(hs_path_t p) { return NAME_OF(PATH_NAME, HS_PATH_N, p); }
const char *hs_rel_name(hs_rel_t r)   { return NAME_OF(REL_NAME,  HS_REL_N,  r); }
const char *hs_win_name(hs_win_t w)   { return NAME_OF(WIN_NAME,  HS_WIN_N,  w); }
const char *hs_pass_name(hs_pass_t p) { return NAME_OF(PASS_NAME, HS_PASS_N, p); }
const char *hs_state_name(hs_state_t s){ return NAME_OF(ST_NAME,  HS_ST_N,   s); }
const char *hs_phase_name(hs_phase_t p){ return NAME_OF(PH_NAME,  HS_PH_N,   p); }

static int name_of(const char **tab, int n, const char *s)
{
    if (!s) return -1;
    for (int i = 0; i < n; i++)
        if (strcmp(tab[i], s) == 0) return i;
    return -1;
}
int hs_act_of(const char *s)  { return name_of(ACT_NAME,  HS_ACT_N,  s); }
int hs_path_of(const char *s) { return name_of(PATH_NAME, HS_PATH_N, s); }
int hs_rel_of(const char *s)  { return name_of(REL_NAME,  HS_REL_N,  s); }

/* ---- the batch FSM ------------------------------------------------------ */

int hs_fsm_ok(hs_state_t st, hs_phase_t ph, hs_state_t *next)
{
    if (st < 0 || st >= HS_ST_N || ph < 0 || ph >= HS_PH_N) return 0;
    switch (ph) {
    case HS_PH_RESET_S1:
        /* Legal from anywhere: this is how a batch comes into existence, and
         * it is also the only way back after an aborted phase. */
        if (next) *next = HS_ST_M_S1;
        return 1;
    case HS_PH_ALLOC_S0:
        /* From M@S1 only. Run on a batch already at M@S0 it would be an S0
         * core rewriting its own M line: no home request, no forward, no
         * entry -- and the row would still be labelled `alloc`. */
        if (st != HS_ST_M_S1) return 0;
        if (next) *next = HS_ST_M_S0;
        return 1;
    case HS_PH_LOOKUP_S1:
        /* From M@S0 only, for the mirror-image reason: an S1 worker writing a
         * batch that is already M@S1 is a local-M hit and counts no lookup. */
        if (st != HS_ST_M_S0) return 0;
        if (next) *next = HS_ST_M_S1;
        return 1;
    default:
        return 0;
    }
}

hs_phase_t hs_act_phase(hs_act_t a)
{
    switch (a) {
    case HS_ACT_ALLOC:
    case HS_ACT_ALLOC_NOENTRY:  return HS_PH_ALLOC_S0;
    case HS_ACT_LOOKUP:
    case HS_ACT_LOOKUP_MISS:    return HS_PH_LOOKUP_S1;
    default:                    return HS_PH_RESET_S1;
    }
}

hs_phase_t hs_act_complement(hs_act_t a)
{
    /* The phase that must run FROZEN to put the batch back at the counted
     * action's start state. For alloc that is the S1 lookup/reset; for lookup
     * it is the S0 allocation prebuild (ds section 3.2). */
    switch (a) {
    case HS_ACT_ALLOC:
    case HS_ACT_ALLOC_NOENTRY:  return HS_PH_LOOKUP_S1;
    case HS_ACT_LOOKUP:
    case HS_ACT_LOOKUP_MISS:    return HS_PH_ALLOC_S0;
    default:                    return HS_PH_RESET_S1;
    }
}

/* ---- gates -------------------------------------------------------------- */

static const char *GATE_NAME[HS_G_N] = {
    "topo_s1", "a_probe_intrac", "a_probe_intracd", "phase_identity",
    "alloc_forward", "alloc_survival", "lookup_hit", "noentry_control",
    "holder_residency", "probe_set", "probe_subtract", "cha_rel",
    "imc_balance", "rate_stability", "device_cache", "pass_match",
    "solo_drift", "freq", "idle"
};

uint32_t hs_required_gates(hs_path_t p, hs_act_t a)
{
    uint32_t m = HS_G_ALL_MASK;

    /* Path-specific: each probe adapter has its own A-entry oracle, and the
     * DCOH-state gate exists only where a DCOH is in the path. */
    if (p == HS_PATH_INTRAC)
        m &= ~(uint32_t)(HS_G_A_PROBE_INTRACD | HS_G_DEVICE_CACHE);
    else
        m &= ~(uint32_t)HS_G_A_PROBE_INTRAC;

    /* G_ALLOC_SURVIVAL decides whether an ALLOC row HAS an x axis. A lookup
     * row's x is net HITME_HIT and does not depend on it, so requiring it
     * there would reject lookup rows for an allocation property. */
    if (a != HS_ACT_ALLOC) m &= ~(uint32_t)HS_G_ALLOC_SURVIVAL;
    if (a != HS_ACT_LOOKUP) m &= ~(uint32_t)HS_G_LOOKUP_HIT;

    /* The two controls are diagnostics of the construction, not bw-lat cells:
     * they carry no rate ladder and no pressure CHA split. */
    if (a == HS_ACT_ALLOC_NOENTRY || a == HS_ACT_LOOKUP_MISS)
        m &= ~(uint32_t)(HS_G_RATE_STABILITY | HS_G_CHA_REL |
                         HS_G_IMC_BALANCE | HS_G_ALLOC_FORWARD);
    else
        m &= ~(uint32_t)HS_G_NOENTRY_CONTROL;

    return m;
}

char *hs_gates_failed_str(uint32_t passed, uint32_t required,
                          char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    buf[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < HS_G_N; i++) {
        uint32_t bit = 1u << i;
        if (!(required & bit) || (passed & bit)) continue;
        const char *nm = GATE_NAME[i];
        size_t need = strlen(nm) + (used ? 1 : 0);
        if (used + need + 1 >= n) break;
        if (used) buf[used++] = ',';
        memcpy(buf + used, nm, strlen(nm));
        used += strlen(nm);
        buf[used] = '\0';
    }
    return buf;
}

char *hs_gate_mask_str(uint32_t passed, uint32_t required, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    size_t k = 0;
    for (int i = 0; i < HS_G_N && k + 1 < n; i++) {
        uint32_t bit = 1u << i;
        buf[k++] = !(required & bit) ? '-' : ((passed & bit) ? '1' : '0');
    }
    buf[k] = '\0';
    return buf;
}

/* ---- csv ---------------------------------------------------------------- */

void hs_csv_header(FILE *f)
{
    if (f) fprintf(f, "%s\n", HS_CSV_HEADER);
}

int hs_csv_ncol(const char *line)
{
    if (!line) return 0;
    int n = 1;
    for (const char *p = line; *p; p++)
        if (*p == ',') n++;
    return n;
}

/* Every string field goes through here.
 *
 * A CSV column that CONTAINS a comma silently becomes two columns and every
 * field after it is off by one, with no diagnostic anywhere -- and the natural
 * spelling of two of these columns (`s1_builder_cpus`, `s0_holder_cpus`) is a
 * comma list. Quoting would defeat hs_csv_ncol(), which is the schema test's
 * only handle on the row, so the separator inside a field becomes `|` instead.
 * The ring is small because at most a handful of string fields are live in one
 * fprintf() argument list. */
#define SV_RING 8
#define SV_LEN  192
static const char *sv(const char *s)
{
    static char ring[SV_RING][SV_LEN];
    static int  cur;
    if (!s) return "";
    if (!strchr(s, ',') && !strchr(s, '\n')) return s;
    char *b = ring[cur];
    cur = (cur + 1) % SV_RING;
    size_t k = 0;
    for (; s[k] && k < SV_LEN - 1; k++)
        b[k] = (s[k] == ',' || s[k] == '\n') ? '|' : s[k];
    b[k] = '\0';
    return b;
}

void hs_csv_row(FILE *f, const hs_cell_t *c, const hs_sample_t *s)
{
    if (!f || !c) return;

    uint32_t req = hs_required_gates(c->path, c->action);
    int admitted = ((c->gates_passed & req) == req) ? 1 : 0;
    char mask[HS_G_N + 1];
    hs_gate_mask_str(c->gates_passed, req, mask, sizeof mask);

    int    sid  = s ? s->sample_id : -1;
    double lat  = s ? s->loaded_latency_ns : -1.0;
    double dlat = s ? s->delta_latency_ns  : -1.0;

    fprintf(f,
        "%d,%s,%s,%s,%s,%s,%d,"                       /* schema..phase       */
        "%s,%s,%d,%s,%d,%d,%s,"                       /* logical..timestamp  */
        "%s,%s,%s,%s,%.4f,"                           /* action..position    */
        "%d,%d,%s,%s,"                                /* home..imc_mix_id    */
        "%d,%d,%lld,%d,"                              /* sets..victim_set    */
        "%s,%s,%d,%d,"                                /* roles               */
        "%llu,%llu,%llu,"                             /* phase time + writes */
        "%.6f,%.6f,"                                  /* attempt mops        */
        "%.3f,%.6f,%.6f,"                             /* survival oracle     */
        "%.6f,%.6f,%.6f,"                             /* net cha             */
        "%.6f,%.6f,"                                  /* lookup hit          */
        "%.6f,%.3f,"                                  /* s0 write, ambient   */
        "%.6f,%.6f,%.6f,%.6f,%.6f,"                   /* corroboration       */
        "%llu,%llu,%s,"                               /* probe ops + opcode  */
        "%.3f,%.3f,%.3f,%.3f,"                        /* latencies           */
        "%.3f,%llu,%s,"                               /* delta, device       */
        "%s,%d,%s\n",                                 /* gates               */
        HS_SCHEMA_VERSION, sv(c->run_id), sv(c->git_sha), sv(c->host_id),
        sv(c->boot_id), sv(c->mapping_epoch), c->phase,
        sv(c->logical_cell), sv(c->cell_id), c->pass_id, hs_win_name(c->win),
        c->batch_rep, sid, sv(c->timestamp_utc),
        hs_act_name(c->action), hs_path_name(c->path), hs_rel_name(c->rel),
        sv(c->rate_level), c->probe_position,
        c->home_socket, c->probe_cha, sv(c->pressure_chas), sv(c->imc_mix_id),
        c->visible_set_count, c->set_depth, c->batch_lines, c->victim_set,
        sv(c->s1_builder_cpus), sv(c->s0_holder_cpus), c->probe_cpu,
        c->controller_cpu,
        (unsigned long long)c->phase_time_ns,
        (unsigned long long)c->completed_s0_writes,
        (unsigned long long)c->completed_s1_writes,
        c->alloc_attempt_mops, c->lookup_attempt_mops,
        c->post_lookup_hits, c->surviving_alloc_mops, c->alloc_survival_yield,
        c->net_hitme_lookup, c->net_hitme_hit, c->net_dir_lookup,
        c->lookup_hit_mops, c->lookup_hit_yield,
        c->s0_write_mops, c->post_drain_ambient_hits,
        c->snoop_sent, c->snoop_rsp_fwd, c->upi_data, c->imc_reads,
        c->imc_writes,
        (unsigned long long)c->probe_setup_ops,
        (unsigned long long)c->probe_final_ops, sv(c->probe_opcode),
        lat, c->solo_before_ns, c->solo_after_ns, c->solo_interp_ns,
        dlat, (unsigned long long)c->device_bstat, sv(c->device_dcoh),
        mask, admitted, sv(c->reject_reason));
}

/* ---- derived quantities ------------------------------------------------- */

double hs_net_event(double loaded, double solo_before, double solo_after,
                    double noise, int *ok)
{
    double base;
    if (solo_before >= 0.0 && solo_after >= 0.0) base = 0.5 * (solo_before + solo_after);
    else if (solo_before >= 0.0)                 base = solo_before;
    else if (solo_after  >= 0.0)                 base = solo_after;
    else                                          base = 0.0;

    double net = loaded - base;
    /* A subtraction below the frozen noise floor means the two windows were
     * not comparable. The ds forbids clamping it to zero: a clamped negative
     * is an invented number that reads as a small positive signal. */
    if (ok) *ok = (net >= -noise) ? 1 : 0;
    return net;
}

double hs_solo_interp(double before_ns, double after_ns)
{
    if (before_ns >= 0.0 && after_ns >= 0.0) return 0.5 * (before_ns + after_ns);
    if (before_ns >= 0.0) return before_ns;
    if (after_ns  >= 0.0) return after_ns;
    return -1.0;
}
