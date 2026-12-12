/**
 * File: src/experiments/hitme_bwlat/hb_plan.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The tables and the row writer declared in hb_plan.h. PURE: no hardware,
 *   no privilege, no globals -- so tests/unit/hb_schema_test.c can hold the
 *   frozen schema to account on a laptop.
 */

#include <string.h>

#include "hb_plan.h"

const char *hb_path_name(hb_path_t p)
{
    switch (p) {
    case HB_PATH_INTERC:  return "InterC";
    case HB_PATH_INTERCD: return "InterCD";
    default:              return "?";
    }
}

const char *hb_rel_name(hb_rel_t r)
{
    switch (r) {
    case HB_REL_SAME: return "same";
    case HB_REL_DIFF: return "diff";
    default:          return "?";
    }
}

const char *hb_win_name(hb_win_t w)
{
    switch (w) {
    case HB_WIN_SOLO_BEFORE: return "solo_before";
    case HB_WIN_LOADED:      return "loaded";
    case HB_WIN_SOLO_AFTER:  return "solo_after";
    default:                 return "?";
    }
}

const char *hb_pass_name(hb_pass_t p)
{
    switch (p) {
    case HB_PASS_H: return "H";
    case HB_PASS_Q: return "Q";
    case HB_PASS_S: return "S";
    default:        return "?";
    }
}

const char *hb_cons_name(hb_cons_t c)
{
    switch (c) {
    case HB_CONS_FLUSH: return "flush";
    case HB_CONS_EVICT: return "evict";
    default:            return "?";
    }
}

/* The InterC local-hit gate has no meaning for a device requester and the
 * DCOH gate has none for a core requester, so neither is required of the
 * other path. Everything else is common. */
uint32_t hb_required_gates(hb_path_t p)
{
    uint32_t g = HB_G_PROBE_HIT | HB_G_PROBE_ROUTE | HB_G_PROBE_STALE
               | HB_G_PRESS_HIT | HB_G_PRESS_STAB | HB_G_NO_SYNC
               | HB_G_ATTEMPT   | HB_G_CHA_REL    | HB_G_IMC_BALANCE
               | HB_G_SET_SPLIT | HB_G_RATE       | HB_G_PASS_MATCH
               | HB_G_SOLO_DRIFT| HB_G_FREQ;
    if (p == HB_PATH_INTERC)  g |= HB_G_INTERC_LOCAL;
    if (p == HB_PATH_INTERCD) g |= HB_G_INTERCD_CACHE;
    return g;
}

static const struct { uint32_t bit; const char *name; } HB_GATE_NAMES[] = {
    { HB_G_PROBE_HIT,    "probe_hit"      },
    { HB_G_PROBE_ROUTE,  "probe_route"    },
    { HB_G_PROBE_STALE,  "probe_stale"    },
    { HB_G_INTERC_LOCAL, "interc_local"   },
    { HB_G_INTERCD_CACHE,"intercd_cache"  },
    { HB_G_PRESS_HIT,    "press_hit"      },
    { HB_G_PRESS_STAB,   "press_stability"},
    { HB_G_NO_SYNC,      "no_sync"        },
    { HB_G_ATTEMPT,      "attempt"        },
    { HB_G_CHA_REL,      "cha_rel"        },
    { HB_G_IMC_BALANCE,  "imc_balance"    },
    { HB_G_SET_SPLIT,    "set_split"      },
    { HB_G_RATE,         "rate"           },
    { HB_G_PASS_MATCH,   "pass_match"     },
    { HB_G_SOLO_DRIFT,   "solo_drift"     },
    { HB_G_FREQ,         "freq"           },
    { HB_G_IDLE,         "idle"           },
};
#define HB_GATE_NAME_N ((int)(sizeof HB_GATE_NAMES / sizeof HB_GATE_NAMES[0]))

char *hb_gates_failed_str(uint32_t passed, uint32_t required, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    buf[0] = '\0';
    size_t used = 0;
    uint32_t bad = required & ~passed;
    for (int i = 0; i < HB_GATE_NAME_N; i++) {
        if (!(bad & HB_GATE_NAMES[i].bit)) continue;
        const char *s = HB_GATE_NAMES[i].name;
        size_t need = strlen(s) + (used ? 1 : 0);
        if (used + need + 1 >= n) break;
        if (used) buf[used++] = ',';
        memcpy(buf + used, s, strlen(s));
        used += strlen(s);
        buf[used] = '\0';
    }
    if (used == 0 && n > 1) { buf[0] = '-'; buf[1] = '\0'; }
    return buf;
}

void hb_csv_header(FILE *f)
{
    if (f) fprintf(f, "%s\n", HB_CSV_HEADER);
}

#define G(bit) (((c->gates_passed) & (bit)) ? 1 : 0)

void hb_csv_row(FILE *f, const hb_cell_t *c, const hb_sample_t *s)
{
    if (!f || !c || !s) return;
    uint32_t req = hb_required_gates(c->probe_path);
    int admitted = ((c->gates_passed & req) == req) ? 1 : 0;

    fprintf(f,
        /* identity */
        "%d,%s,%s,%s,%s,%s,%s,%d,%s,%d,%llu,"
        /* placement */
        "%s,%s,%s,%s,%d,%d,"
        "%s,%s,%d,%d,"
        /* probe bank */
        "%s,%d,%.1f,%.1f,"
        /* pressure plan */
        "%s,%s,%.6f,"
        "%llu,%llu,%llu,"
        "%.6f,%.6f,%.6f,%.6f,"
        "%.6f,%.6f,%.6f,%.6f,"
        /* the sample */
        "%d,%llu,%llu,%.3f,%d,%.3f,%.3f,"
        /* CHA X, per probe op */
        "%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,"
        /* home memory path */
        "%.6f,%.6f,%.6f,%.6f,%s,"
        /* device */
        "%llu,%llu,%s,%.6f,%.6f,"
        /* machine */
        "%llu,%llu,%.1f,"
        /* gates */
        "%d,%d,%d,%d,%d,"
        "%d,%d,%d,%d,%d,"
        "%d,%d,%d,%d,%d,%d,%d\n",
        HB_SCHEMA_VERSION, c->run_id, c->git_sha, c->host_id, c->boot_id,
        c->mapping_epoch, c->logical_cell_id, c->pass_id, c->cell_id, c->rep,
        (unsigned long long)c->seed,

        hb_path_name(c->probe_path), c->probe_requester, c->probe_estimator,
        hb_rel_name(c->cha_rel), c->probe_cha, c->probe_imc,

        c->pressure_cha_weight_id, c->pressure_imc_weight_id,
        c->probe_set_half, c->pressure_set_half,

        c->probe_batch_id, c->probe_batch_entries,
        c->probe_entry_age_p50_ns, c->probe_entry_age_p99_ns,

        c->pressure_topology_id, c->pressure_target_frac,
        c->pressure_target_attempt_mops,

        (unsigned long long)c->pressure_s0_completed_writes,
        (unsigned long long)c->pressure_s1_completed_writes,
        (unsigned long long)c->pressure_elapsed_ns,

        c->pressure_attempt_mops, c->pressure_lookup_mops,
        c->pressure_hit_mops, c->pressure_dir_mops,
        c->pressure_hit_per_lookup, c->pressure_hit_efficiency,
        c->pressure_zero_bin_frac, c->pressure_hit_cv,

        s->sample_id, (unsigned long long)s->sample_ops,
        (unsigned long long)s->sample_ticks, s->sample_ns,
        s->probe_local_hit, s->solo_interp_ns, s->delta_sample_ns,

        c->cha_lookup, c->cha_hit, c->cha_dir, c->cha_tor_ins, c->cha_tor_occ,
        c->cha_rrq_ins, c->cha_snoop_rsp_i,

        c->m2m_imc_reads, c->m2m_dir_lookup,
        c->imc_cas_rd_total, c->imc_cas_wr_total, c->imc_cas_vector,

        (unsigned long long)c->device_completed_ops,
        (unsigned long long)c->device_serial_cycles,
        c->device_hint, c->dcoh_hit, c->dcoh_evict,

        (unsigned long long)c->core_cycles, (unsigned long long)c->core_ref_cycles,
        c->temperature_c,

        G(HB_G_PROBE_HIT), G(HB_G_PROBE_ROUTE), G(HB_G_PROBE_STALE),
        G(HB_G_INTERC_LOCAL), G(HB_G_INTERCD_CACHE),
        G(HB_G_PRESS_HIT), G(HB_G_PRESS_STAB), G(HB_G_NO_SYNC),
        G(HB_G_ATTEMPT), G(HB_G_CHA_REL),
        G(HB_G_IMC_BALANCE), G(HB_G_SET_SPLIT), G(HB_G_RATE),
        G(HB_G_PASS_MATCH), G(HB_G_SOLO_DRIFT), G(HB_G_FREQ),
        admitted);
}

#undef G

int hb_csv_ncol(const char *line)
{
    if (!line) return 0;
    int n = 1;
    for (const char *p = line; *p; p++) if (*p == ',') n++;
    return n;
}
