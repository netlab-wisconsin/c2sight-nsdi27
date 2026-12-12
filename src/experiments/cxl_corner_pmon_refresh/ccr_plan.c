/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_plan.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: See ccr_plan.h. Pure logic; no hardware, no I/O.
 */

#include "ccr_plan.h"

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ names -- */

const char *ccr_home_name(ccr_home_t h)
{
    return h == CCR_HOME_LS ? "S1" : h == CCR_HOME_RS ? "S0" : "?";
}

const char *ccr_home_label(ccr_home_t h)
{
    return h == CCR_HOME_LS ? "LS" : h == CCR_HOME_RS ? "RS" : "?";
}

const char *ccr_holder_name(ccr_holder_t h)
{
    switch (h) {
    case CCR_HOLD_NONE: return "none";
    case CCR_HOLD_LS:   return "LS";
    case CCR_HOLD_RS:   return "RS";
    }
    return "?";
}

const char *ccr_state_name(ccr_state_t s)
{
    switch (s) {
    case CCR_ST_M: return "M";
    case CCR_ST_E: return "E";
    case CCR_ST_S: return "S";
    case CCR_ST_I: return "I";
    default:       return "?";
    }
}

static const char *const OP_NAME[CCR_OP_N] = {
    "RdCurr", "RdShared", "RdOwn", "RdOwnNoData", "WOWrInvF", "ItoMWr"
};
static const char *const OP_SUFFIX[CCR_OP_N] = {
    "CXL_R-nc", "CXL_R-shared", "CXL_R-owned",
    "CXL_W-owned", "CXL_W-nc", "CXL_W-nc_push"
};

const char *ccr_op_name(ccr_op_t o)
{
    return (o >= 0 && o < CCR_OP_N) ? OP_NAME[o] : "?";
}

const char *ccr_op_suffix(ccr_op_t o)
{
    return (o >= 0 && o < CCR_OP_N) ? OP_SUFFIX[o] : "?";
}

const char *ccr_flush_name(ccr_flush_t f)
{
    switch (f) {
    case CCR_FL_LINE: return "F";
    case CCR_FL_HOST: return "FH";
    case CCR_FL_DEV:  return "FD";
    default:          return "?";
    }
}

const char *ccr_part_name(ccr_part_t p)
{
    return p == CCR_PART_HOSTMEM ? "host_memory_cache"
         : p == CCR_PART_HDM_HB  ? "HDM_cache" : "?";
}

int ccr_op_is_write(ccr_op_t o)
{
    return o == CCR_OP_RDOWNNODATA || o == CCR_OP_WOWRINVF || o == CCR_OP_ITOMWR;
}

int ccr_op_parse(const char *s, ccr_op_t *out)
{
    if (!s || !out) return -1;
    for (int i = 0; i < CCR_OP_N; i++)
        if (strcmp(s, OP_NAME[i]) == 0 || strcmp(s, OP_SUFFIX[i]) == 0) {
            *out = (ccr_op_t)i;
            return 0;
        }
    return -1;
}

int ccr_state_parse(const char *s, ccr_state_t *out)
{
    if (!s || !out) return -1;
    for (int i = 0; i < CCR_ST_N; i++)
        if (strcmp(s, ccr_state_name((ccr_state_t)i)) == 0) {
            *out = (ccr_state_t)i;
            return 0;
        }
    return -1;
}

/* ------------------------------------------------------------- the matrix -- */

/* The seven (holder, state) groups of one home, in coverage.csv order. I is
 * ONE group, not two: it has no holder, so it cannot be repeated per flusher.
 * That is the ds's named arithmetic trap (84, never 96). */
typedef struct { ccr_holder_t holder; ccr_state_t state; } grp_t;
static const grp_t GROUP[7] = {
    { CCR_HOLD_LS,   CCR_ST_M }, { CCR_HOLD_LS,   CCR_ST_E },
    { CCR_HOLD_LS,   CCR_ST_S }, { CCR_HOLD_RS,   CCR_ST_M },
    { CCR_HOLD_RS,   CCR_ST_E }, { CCR_HOLD_RS,   CCR_ST_S },
    { CCR_HOLD_NONE, CCR_ST_I },
};

/* Requester is always the device on LS, so the path is a property of where
 * the copy is and, when there is none, of where the home is. */
static int path_of(ccr_home_t home, ccr_holder_t holder)
{
    if (holder == CCR_HOLD_LS) return 1;
    if (holder == CCR_HOLD_RS) return 3;
    return home == CCR_HOME_LS ? 2 : 4;
}

/* The middle node of the corner string. For a held line it is the holder; for
 * I it is the CONSTRUCTOR, which the frozen list fixes at S0 for both homes. */
static const char *start_node(ccr_holder_t holder)
{
    switch (holder) {
    case CCR_HOLD_LS: return "S1";
    case CCR_HOLD_RS: return "S0";
    default:          return "S0";
    }
}

/* Phase B is the ds's first question plus its same-pool controls: LS home,
 * LS holder, the three READS on E and S, and the same three reads on M and I
 * of that same pool. Everything else is phase C. */
static int is_phase_b(ccr_home_t home, ccr_holder_t holder,
                      ccr_state_t state, ccr_op_t op)
{
    if (home != CCR_HOME_LS) return 0;
    if (ccr_op_is_write(op)) return 0;
    if (state == CCR_ST_I)   return holder == CCR_HOLD_NONE;
    return holder == CCR_HOLD_LS;
}

int ccr_plan_demand(ccr_cell_t *out, int max)
{
    if (!out || max < CCR_N_DEMAND) return -1;

    int n = 0;
    for (int h = 0; h < 2; h++)
        for (int g = 0; g < 7; g++)
            for (int o = 0; o < CCR_OP_N; o++) {
                ccr_cell_t *c = &out[n];
                memset(c, 0, sizeof(*c));
                c->idx    = n;
                c->home   = (ccr_home_t)h;
                c->holder = GROUP[g].holder;
                c->state  = GROUP[g].state;
                c->op     = (ccr_op_t)o;
                c->path   = path_of(c->home, c->holder);
                c->phase  = is_phase_b(c->home, c->holder, c->state, c->op)
                            ? 'B' : 'C';
                snprintf(c->corner, sizeof(c->corner), "%s.%s_%s.%s",
                         ccr_home_name(c->home), start_node(c->holder),
                         ccr_state_name(c->state), ccr_op_suffix(c->op));
                snprintf(c->cell_id, sizeof(c->cell_id), "D%03d", n + 1);
                n++;
            }
    return n;
}

/* ------------------------------------------------------- the flush matrix -- */

/* flush_coverage.csv, row for row. Written out rather than generated from a
 * product because rows F025/F026 are DELIBERATE asymmetries -- a generator
 * that produced them from a rule would also silently "fix" them. */
typedef struct {
    const char *home;
    ccr_flush_t fl;
    uint8_t     hint;
    ccr_state_t st;
    const char *seed_hint;
    int         resident;
    ccr_part_t  seed_part;
    ccr_part_t  expect_part;
    int         seed_thdm, flush_thdm;
    const char *role;
} frow_t;

#define MEAS "flush_measurement"
#define EMPT "empty_control"
#define XCTL "cross_partition_control"

static const frow_t FROW[CCR_N_FLUSH] = {
 {"LS", CCR_FL_LINE,0x4,CCR_ST_I,"none",    0, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,EMPT},
 {"LS", CCR_FL_LINE,0x4,CCR_ST_S,"CS_read", 1, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"LS", CCR_FL_LINE,0x4,CCR_ST_E,"CO_read", 1, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"LS", CCR_FL_LINE,0x4,CCR_ST_M,"CO_write",1, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"RS", CCR_FL_LINE,0x4,CCR_ST_I,"none",    0, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,EMPT},
 {"RS", CCR_FL_LINE,0x4,CCR_ST_S,"CS_read", 1, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"RS", CCR_FL_LINE,0x4,CCR_ST_E,"CO_read", 1, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"RS", CCR_FL_LINE,0x4,CCR_ST_M,"CO_write",1, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"HDM",CCR_FL_LINE,0x4,CCR_ST_I,"none",    0, CCR_PART_HDM_HB, CCR_PART_HDM_HB, 1,1,EMPT},
 {"HDM",CCR_FL_LINE,0x4,CCR_ST_S,"CS_read", 1, CCR_PART_HDM_HB, CCR_PART_HDM_HB, 1,1,MEAS},
 {"HDM",CCR_FL_LINE,0x4,CCR_ST_E,"CO_read", 1, CCR_PART_HDM_HB, CCR_PART_HDM_HB, 1,1,MEAS},
 {"HDM",CCR_FL_LINE,0x4,CCR_ST_M,"CO_write",1, CCR_PART_HDM_HB, CCR_PART_HDM_HB, 1,1,MEAS},
 {"LS", CCR_FL_HOST,0x5,CCR_ST_I,"none",    0, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,EMPT},
 {"LS", CCR_FL_HOST,0x5,CCR_ST_S,"CS_read",16, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"LS", CCR_FL_HOST,0x5,CCR_ST_E,"CO_read",16, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"LS", CCR_FL_HOST,0x5,CCR_ST_M,"CO_write",16,CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"RS", CCR_FL_HOST,0x5,CCR_ST_I,"none",    0, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,EMPT},
 {"RS", CCR_FL_HOST,0x5,CCR_ST_S,"CS_read",16, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"RS", CCR_FL_HOST,0x5,CCR_ST_E,"CO_read",16, CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"RS", CCR_FL_HOST,0x5,CCR_ST_M,"CO_write",16,CCR_PART_HOSTMEM,CCR_PART_HOSTMEM,0,0,MEAS},
 {"HDM",CCR_FL_DEV, 0x6,CCR_ST_I,"none",    0, CCR_PART_HDM_HB, CCR_PART_HDM_HB, 1,0,EMPT},
 {"HDM",CCR_FL_DEV, 0x6,CCR_ST_S,"CS_read",16, CCR_PART_HDM_HB, CCR_PART_HDM_HB, 1,0,MEAS},
 {"HDM",CCR_FL_DEV, 0x6,CCR_ST_E,"CO_read",16, CCR_PART_HDM_HB, CCR_PART_HDM_HB, 1,0,MEAS},
 {"HDM",CCR_FL_DEV, 0x6,CCR_ST_M,"CO_write",16,CCR_PART_HDM_HB, CCR_PART_HDM_HB, 1,0,MEAS},
 /* F025: seed the HDM partition, then flush the HOST cache. The residents
  * must SURVIVE -- that is the partition proof, not a second emptying. */
 {"HDM",CCR_FL_HOST,0x5,CCR_ST_M,"CO_write",16,CCR_PART_HDM_HB, CCR_PART_HOSTMEM,1,0,XCTL},
 /* F026: the mirror. Seed LS host DRAM, then FD. */
 {"LS", CCR_FL_DEV, 0x6,CCR_ST_M,"CO_write",16,CCR_PART_HOSTMEM,CCR_PART_HDM_HB, 0,0,XCTL},
};

int ccr_plan_flush(ccr_flush_cell_t *out, int max)
{
    if (!out || max < CCR_N_FLUSH) return -1;

    for (int i = 0; i < CCR_N_FLUSH; i++) {
        const frow_t *r = &FROW[i];
        ccr_flush_cell_t *c = &out[i];
        memset(c, 0, sizeof(*c));
        c->idx = i;
        snprintf(c->cell_id, sizeof(c->cell_id), "F%03d", i + 1);
        snprintf(c->home, sizeof(c->home), "%s", r->home);
        c->seed_part        = r->seed_part;
        c->expect_part      = r->expect_part;
        c->flush            = r->fl;
        c->flush_hint       = r->hint;
        c->req_state        = r->st;
        snprintf(c->seed_hint, sizeof(c->seed_hint), "%s", r->seed_hint);
        c->resident_lines   = r->resident;
        c->seed_target_hdm  = r->seed_thdm;
        c->flush_target_hdm = r->flush_thdm;
        c->d2h_bypass       = 0;   /* phase F is Host Bias. FD is NOT Device Bias. */
        snprintf(c->role, sizeof(c->role), "%s", r->role);
    }
    return CCR_N_FLUSH;
}

/* ------------------------------------------------------------------ gates -- */

static const struct { unsigned bit; const char *name; } GATE[] = {
    { CCR_G_TOPOLOGY_MAP, "G_TOPOLOGY_MAP" },
    { CCR_G_STATE_DATA,   "G_STATE_DATA"   },
    { CCR_G_N_CLASS,      "G_N_CLASS"      },
    { CCR_G_COUNTER,      "G_COUNTER"      },
    { CCR_G_WINDOW_NULL,  "G_WINDOW_NULL"  },
    { CCR_G_POSITIVE,     "G_POSITIVE"     },
    { CCR_G_CLOCK,        "G_CLOCK"        },
    { CCR_G_POOL_MATCH,   "G_POOL_MATCH"   },
    { CCR_G_TAIL,         "G_TAIL"         },
    { CCR_G_PRECISION,    "G_PRECISION"    },
};

const char *ccr_gate_name(unsigned bit)
{
    for (size_t i = 0; i < sizeof(GATE) / sizeof(GATE[0]); i++)
        if (GATE[i].bit == bit) return GATE[i].name;
    return "?";
}

char *ccr_gate_str(unsigned flags, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    buf[0] = '\0';
    size_t used = 0;
    for (size_t i = 0; i < sizeof(GATE) / sizeof(GATE[0]); i++) {
        if (!(flags & GATE[i].bit)) continue;
        int w = snprintf(buf + used, n - used, "%s%s",
                         used ? "|" : "", GATE[i].name);
        if (w < 0 || (size_t)w >= n - used) { buf[n - 1] = '\0'; return buf; }
        used += (size_t)w;
    }
    if (!used) snprintf(buf, n, "ok");
    return buf;
}
