/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_pmon.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: See ccr_pmon.h.
 *
 *   EVERY ENCODING HERE IS COPIED FROM A READER THAT WAS ALREADY VALIDATED IN
 *   THIS TREE -- src/experiments/cacheline_latency/pmon_figs.c's pass table and
 *   include/platform/plat_msr.h's constant block. ds section 1 forbids
 *   re-inventing them, and the tree has been wrong before by "deriving" a
 *   write twin from a read encoding.
 */

#include "ccr_pmon.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/plat_msr.h"

/* Spellings the validated readers use; kept local so this file has no
 * dependency on cacheline_latency's private header. */
#define CCR_TOR_EXT(x)        (((uint64_t)(x)) << 32)
#define CCR_UM_OSB_BCST       0x1F   /* the five broadcast-causing bits      */
#define CCR_UM_HITME_MISS_RD  0x80   /* remote read/inval missed HitMe       */
/* The LLC_LOOKUP spellings are the L0 macros since 2026-09-11 (plat_msr.h,
 * Tables 2-74 and 2-89); the values did not move. */
#define CCR_LLC_REQ_ANY_EXT   (LLC_XTRA_ANY_ALL << LLC_XTRA_SHIFT)  /* any req/src/home */
#define CCR_SF_ST_S           UM_LLC_LOOKUP_SF_S
#define CCR_SF_ST_E           UM_LLC_LOOKUP_SF_E
#define CCR_SF_ST_H           UM_LLC_LOOKUP_SF_H

struct pass_def {
    const char      *name;
    plat_cha_evt_t   evt[CCR_MAX_EVT];
    int              nevt;
};

/* TOR_OCCUPANCY (0x36) is COUNTER-0 ONLY, so it must be slot 0 in the two
 * residency passes -- the same layout every other residency reader here uses. */
static const struct pass_def PASS[CCR_PASS_N] = {
    [CCR_PASS_MEM] = { "mem", { { NULL, 0, 0, 0 } }, 0 },
    [CCR_PASS_DIR] = { "dir", {
        { "dir_lookup_snp",   CHA_EV_DIR_LOOKUP,  UM_DIR_LOOKUP_SNP,    0 },
        { "dir_lookup_nosnp", CHA_EV_DIR_LOOKUP,  UM_DIR_LOOKUP_NO_SNP, 0 },
        { "osb_bcst",         CHA_EV_OSB,         CCR_UM_OSB_BCST,      0 },
        { "snoops_sent_all",  CHA_EV_SNOOPS_SENT, UM_SNOOPS_SENT_ALL,   0 },
    }, 4 },
    [CCR_PASS_SF] = { "sf", {
        { "sf_s",         CHA_EV_LLC_LOOKUP,   CCR_SF_ST_S, CCR_LLC_REQ_ANY_EXT },
        { "sf_e",         CHA_EV_LLC_LOOKUP,   CCR_SF_ST_E, CCR_LLC_REQ_ANY_EXT },
        { "sf_h",         CHA_EV_LLC_LOOKUP,   CCR_SF_ST_H, CCR_LLC_REQ_ANY_EXT },
        { "hitme_lookup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    }, 4 },
    [CCR_PASS_TOR_INS] = { "tor_ins", {
        { "tor_ins_prq", CHA_EV_TOR_INSERTS, TOR_UMASK_PRQ_NON_IOSF,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_ins_rrq", CHA_EV_TOR_INSERTS, TOR_UMASK_RRQ,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_ins_ipq", CHA_EV_TOR_INSERTS, TOR_UMASK_IPQ,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_ins_all", CHA_EV_TOR_INSERTS, TOR_UMASK_ALL,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },
    }, 4 },
    [CCR_PASS_TOR_PRQ] = { "tor_prq", {
        { "tor_occ_prq", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_PRQ_NON_IOSF,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },                 /* ctr0 only */
        { "tor_ins_prq", CHA_EV_TOR_INSERTS,   TOR_UMASK_PRQ_NON_IOSF,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_clk",     CHA_EV_CLOCKTICKS,    0, 0 },
    }, 3 },
    [CCR_PASS_TOR_RRQ] = { "tor_rrq", {
        { "tor_occ_rrq", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ_OCC_UNDOC,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },                 /* ctr0 only */
        { "tor_ins_rrq", CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_clk",     CHA_EV_CLOCKTICKS,    0, 0 },
    }, 3 },
    /* ---- the 2026-09-09 additions (HDM breakdown refresh, ds section 5.1) --
     * TOR_OCCUPANCY (0x36) is counter-0 only, so the IPQ residency keeps the
     * same slot-0 layout as tor_prq / tor_rrq. SNOOPS_SENT's LOCAL/REMOTE
     * name the request's ORIGIN, not the snoop's destination -- the ds says
     * so in as many words, and the CSV must not be read the other way. */
    [CCR_PASS_TOR_IPQ] = { "tor_ipq", {
        { "tor_occ_ipq", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IPQ,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },                 /* ctr0 only */
        { "tor_ins_ipq", CHA_EV_TOR_INSERTS,   TOR_UMASK_IPQ,
          CCR_TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_clk",     CHA_EV_CLOCKTICKS,    0, 0 },
    }, 3 },
    [CCR_PASS_SNOOP_SPLIT] = { "snoop_split", {
        { "snp_bcst_local",   CHA_EV_SNOOPS_SENT, UM_SNOOPS_SENT_BCST_LOCAL,    0 },
        { "snp_bcst_remote",  CHA_EV_SNOOPS_SENT, UM_SNOOPS_SENT_BCST_REMOTE,   0 },
        { "snp_direct_local", CHA_EV_SNOOPS_SENT, UM_SNOOPS_SENT_DIRECT_LOCAL,  0 },
        { "snp_direct_remote",CHA_EV_SNOOPS_SENT, UM_SNOOPS_SENT_DIRECT_REMOTE, 0 },
    }, 4 },
    [CCR_PASS_SNOOP_RESP] = { "snoop_resp", {
        { "snp_rsp_i",   CHA_EV_SNOOP_RESP, UM_SNOOP_RESP_RSPI,    0 },
        { "snp_rsp_s",   CHA_EV_SNOOP_RESP, UM_SNOOP_RESP_RSPS,    0 },
        { "snp_rsp_fwd", CHA_EV_SNOOP_RESP, UM_SNOOP_RESP_FWD_ANY, 0 },
        { "snp_rsp_wb",  CHA_EV_SNOOP_RESP, UM_SNOOP_RESP_WB_ANY,  0 },
    }, 4 },
    [CCR_PASS_PRQ_REJ] = { "prq_reject", {
        { "rxc_ins_prq",     CHA_EV_RxC_INSERTS,      UM_RXC_INS_PRQ,     0 },
        { "rxc_ins_prq_rej", CHA_EV_RxC_INSERTS,      UM_RXC_INS_PRQ_REJ, 0 },
        { "rxc_prq1_rej",    CHA_EV_RxC_PRQ1_REJECT,  UM_RXC_REJ1_STRUCT, 0 },
    }, 3 },
    [CCR_PASS_HITME] = { "hitme", {
        { "hitme_hit",      CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,     0 },
        { "hitme_miss",     CHA_EV_HITME_MISS,   CCR_UM_HITME_MISS_RD, 0 },
        { "dir_update_ha",  CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_HA,     0 },
        { "dir_update_tor", CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_TOR,    0 },
    }, 4 },
    /* llc_breakdown_counters (ds 2026-09-11 s6.2): the smoke's alive LLC
     * request classes, encodings and names identical to pmon_figs.c PASS_S.
     * "llc_req" contains no other pass name: pass_selected() is strstr(). */
    [CCR_PASS_LLC_REQ] = { "llc_req", {
        { "llc_drd_any",         CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          LLC_XTRA_DRD_ALL << LLC_XTRA_SHIFT },
        { "llc_rfo_any",         CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          LLC_XTRA_RFO_ALL << LLC_XTRA_SHIFT },
        { "llc_wr_local",        CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          (LLC_XTRA_BIT_WRITES | LLC_XTRA_BIT_LOCAL | LLC_XTRA_HOM_BOTH)
              << LLC_XTRA_SHIFT },
        { "llc_wr_manual_local", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          LLC_XTRA_WRITE_LOCAL << LLC_XTRA_SHIFT },
    }, 4 },
};

static const plat_imc_evt_t IMC_EVT[CCR_IMC_EVTS] = {
    { "cas_rd", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_RD },
    { "cas_wr", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_WR },
};
static const plat_imc_evt_t M2M_EVT[CCR_M2M_EVTS] = {
    { "m2m_rd", PLAT_M2M_EV_IMC_READS,  PLAT_M2M_UM_IMC_READS_ALL  },
    { "m2m_wr", PLAT_M2M_EV_IMC_WRITES, PLAT_M2M_UM_IMC_WRITES_ALL },
};

struct ccr_pmon {
    plat_cha_t *cha;          /* borrowed; the caller owns it */
    int         nsock;
    ccr_pass_t  pass;
    plat_imc_t *imc[2];
    plat_imc_t *m2m[2];
    int counting;
    ccr_boundary_t boundary;
};

const plat_imc_evt_t *ccr_pmon_imc_evt(int *n) { if (n) *n = CCR_IMC_EVTS; return IMC_EVT; }
const plat_imc_evt_t *ccr_pmon_m2m_evt(int *n) { if (n) *n = CCR_M2M_EVTS; return M2M_EVT; }

const char *ccr_pass_name(ccr_pass_t p)
{
    return (p >= 0 && p < CCR_PASS_N) ? PASS[p].name : "?";
}

int ccr_pass_parse(const char *s, ccr_pass_t *out)
{
    if (!s || !out) return -1;
    for (int i = 0; i < CCR_PASS_N; i++)
        if (strcmp(s, PASS[i].name) == 0) { *out = (ccr_pass_t)i; return 0; }
    return -1;
}

const char *ccr_seg_name(ccr_seg_t s)
{
    switch (s) {
    case CCR_SEG_OP:    return "op";
    case CCR_SEG_TAIL:  return "tail";
    case CCR_SEG_TOTAL: return "total";
    default:            return "?";
    }
}

const char *ccr_arm_name(ccr_arm_t a)
{
    switch (a) {
    case CCR_ARM_IDLE_BEFORE: return "idle_before";
    case CCR_ARM_WORK:        return "work";
    case CCR_ARM_IDLE_AFTER:  return "idle_after";
    case CCR_ARM_NULL_A:      return "null_a";
    case CCR_ARM_NULL_B:      return "null_b";
    default:                  return "?";
    }
}

/* ------------------------------------------------------------------ open -- */

ccr_pmon_t *ccr_pmon_open(plat_cha_t *cha, int nsock)
{
    if (nsock < 1) nsock = 1;
    if (nsock > 2) nsock = 2;

    ccr_pmon_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->cha   = cha;
    m->nsock = nsock;
    m->pass  = CCR_PASS_MEM;

    int any = 0;
    for (int s = 0; s < nsock; s++) {
        m->imc[s] = plat_imc_open(s, IMC_EVT, CCR_IMC_EVTS);
        m->m2m[s] = plat_m2m_open(s, M2M_EVT, CCR_M2M_EVTS);
        if (m->imc[s] || m->m2m[s]) any = 1;
    }
    if (!any && !cha) { free(m); return NULL; }
    ccr_pmon_enable(m, 0);
    return m;
}

int ccr_pmon_program(ccr_pmon_t *m, ccr_pass_t pass)
{
    if (!m || pass < 0 || pass >= CCR_PASS_N) { errno = EINVAL; return -1; }
    m->pass = pass;
    if (PASS[pass].nevt == 0) return 0;      /* memory-only pass */
    if (!m->cha) { errno = ENODEV; return -1; }
    return plat_cha_program(m->cha, PASS[pass].evt, PASS[pass].nevt);
}

static uint64_t mono_ns(void);

int ccr_pmon_enable(ccr_pmon_t *m, int on)
{
    if (!m) { errno = EINVAL; return -1; }
    int n = 0;
    if (on)
        for (int s = 0; s < m->nsock; s++) m->boundary.ok[s] = 1;
    /* Open RS then LS, close LS then RS. The LS control thread must not
     * count a remote-socket MSR call inside the LS window. */
    if (!on) {
        for (int s = m->nsock - 1; s >= 0; s--) {
            plat_cha_boundary_t b;
            if (plat_cha_shutter_socket(m->cha, s, 1, &b) < 0)
                m->boundary.ok[s] = 0;
            m->boundary.close_ns[s] = b.midpoint_ns;
            m->boundary.close_span_ns[s] = b.span_ns;
        }
    }
    for (int s = 0; s < m->nsock; s++) {
        if (m->imc[s]) {
            int r = plat_imc_enable(m->imc[s], on);
            if (r != plat_imc_nbox(m->imc[s]) * CCR_IMC_EVTS)
                m->boundary.ok[s] = 0;
            if (r > 0) n += r;
        }
        if (m->m2m[s]) {
            int r = plat_imc_enable(m->m2m[s], on);
            if (r != plat_imc_nbox(m->m2m[s]) * CCR_M2M_EVTS)
                m->boundary.ok[s] = 0;
            if (r > 0) n += r;
        }
    }
    if (on) {
        for (int s = 0; s < m->nsock; s++) {
            plat_cha_boundary_t b;
            if (plat_cha_shutter_socket(m->cha, s, 0, &b) < 0)
                m->boundary.ok[s] = 0;
            m->boundary.open_ns[s] = b.midpoint_ns;
            m->boundary.open_span_ns[s] = b.span_ns;
        }
    }
    m->counting = !!on;
    return n;
}

void ccr_pmon_boundary(const ccr_pmon_t *m, ccr_boundary_t *out)
{
    if (m && out) *out = m->boundary;
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int ccr_pmon_snap(ccr_pmon_t *m, ccr_snap_t *out)
{
    if (!m || !out) { errno = EINVAL; return -1; }
    if (m->counting) { errno = EBUSY; return -1; }
    memset(out, 0, sizeof(*out));
    out->ns = mono_ns();
    if (m->cha && PASS[m->pass].nevt) plat_cha_snap(m->cha, &out->cha);
    for (int s = 0; s < m->nsock; s++) {
        if (m->imc[s]) plat_imc_snap_status(m->imc[s], NULL, &out->imc[s]);
        if (m->m2m[s]) plat_imc_snap_status(m->m2m[s], NULL, &out->m2m[s]);
    }
    return 0;
}

/* -------------------------------------------------------------- accessors -- */

int ccr_pmon_nsock(const ccr_pmon_t *m) { return m ? m->nsock : 0; }

int ccr_pmon_imc_nbox(const ccr_pmon_t *m, int sock)
{
    if (!m || sock < 0 || sock >= m->nsock) return 0;
    return plat_imc_nbox(m->imc[sock]);
}

int ccr_pmon_m2m_nbox(const ccr_pmon_t *m, int sock)
{
    if (!m || sock < 0 || sock >= m->nsock) return 0;
    return plat_imc_nbox(m->m2m[sock]);
}

int ccr_pmon_imc_box_id(const ccr_pmon_t *m, int sock, int b)
{
    if (!m || sock < 0 || sock >= m->nsock) return -1;
    return plat_imc_box_id(m->imc[sock], b);
}

int ccr_pmon_m2m_box_id(const ccr_pmon_t *m, int sock, int b)
{
    if (!m || sock < 0 || sock >= m->nsock) return -1;
    return plat_imc_box_id(m->m2m[sock], b);
}

int ccr_pmon_unavailable(const ccr_pmon_t *m)
{
    if (!m) return -1;
    int n = 0;
    for (int s = 0; s < m->nsock; s++) {
        if (m->imc[s]) n += plat_imc_unavailable(m->imc[s]);
        else           n += CCR_IMC_EVTS;   /* a handle that never opened  */
        if (m->m2m[s]) n += plat_imc_unavailable(m->m2m[s]);
        else           n += CCR_M2M_EVTS;
    }
    return n;
}

int ccr_pmon_cha_nevt(const ccr_pmon_t *m)
{
    return m ? PASS[m->pass].nevt : 0;
}

const char *ccr_pmon_cha_evt_name(const ccr_pmon_t *m, int slot)
{
    if (!m || slot < 0 || slot >= PASS[m->pass].nevt) return "";
    return PASS[m->pass].evt[slot].name;
}

uint8_t ccr_pmon_cha_evt_event(const ccr_pmon_t *m, int slot)
{
    if (!m || slot < 0 || slot >= PASS[m->pass].nevt) return 0;
    return PASS[m->pass].evt[slot].event;
}

uint8_t ccr_pmon_cha_evt_umask(const ccr_pmon_t *m, int slot)
{
    if (!m || slot < 0 || slot >= PASS[m->pass].nevt) return 0;
    return PASS[m->pass].evt[slot].umask;
}

uint64_t ccr_pmon_cha_evt_ext(const ccr_pmon_t *m, int slot)
{
    if (!m || slot < 0 || slot >= PASS[m->pass].nevt) return 0;
    return PASS[m->pass].evt[slot].umask_ext;
}

static int win_one(const plat_imc_status_t *a, const plat_imc_status_t *b,
                   int box, int evt, int64_t *d,
                   uint64_t *en, uint64_t *run)
{
    uint64_t e = 0, r = 0;
    int64_t  v = 0;
    int ok = plat_imc_status_window(a, b, box, evt, &v, &e, &r);
    if (en)  *en  = e;
    if (run) *run = r;
    if (ok && d) *d = v;
    return ok;
}

int ccr_win_imc(const ccr_snap_t *a, const ccr_snap_t *b,
                int sock, int box, int evt, int64_t *d,
                uint64_t *enabled_ns, uint64_t *running_ns)
{
    if (!a || !b || sock < 0 || sock > 1) return 0;
    return win_one(&a->imc[sock], &b->imc[sock], box, evt, d,
                   enabled_ns, running_ns);
}

int ccr_win_m2m(const ccr_snap_t *a, const ccr_snap_t *b,
                int sock, int box, int evt, int64_t *d,
                uint64_t *enabled_ns, uint64_t *running_ns)
{
    if (!a || !b || sock < 0 || sock > 1) return 0;
    return win_one(&a->m2m[sock], &b->m2m[sock], box, evt, d,
                   enabled_ns, running_ns);
}

int64_t ccr_win_cha(const ccr_pmon_t *m, const ccr_snap_t *a,
                    const ccr_snap_t *b, int sock, int cha, int slot)
{
    if (!m || !m->cha || !a || !b) return 0;
    plat_cha_delta_t d;
    plat_cha_delta(&a->cha, &b->cha, &d);
    return plat_cha_at(&d, sock, cha, slot);
}

void ccr_win_cha_all(const ccr_pmon_t *m, const ccr_snap_t *a,
                     const ccr_snap_t *b, plat_cha_delta_t *out)
{
    if (!out) return;
    if (!m || !m->cha || !a || !b) { memset(out, 0, sizeof(*out)); return; }
    plat_cha_delta(&a->cha, &b->cha, out);
}

int ccr_pmon_cha_active(const ccr_pmon_t *m, int sock, int cha)
{
    if (!m || !m->cha) return 0;
    int list[PLAT_CHA_MAX];
    int n = plat_cha_active_list(m->cha, sock, list, PLAT_CHA_MAX);
    for (int i = 0; i < n; i++) if (list[i] == cha) return 1;
    return 0;
}

void ccr_pmon_dump_events(const ccr_pmon_t *m, ccr_pass_t pass, FILE *f)
{
    if (!f || pass < 0 || pass >= CCR_PASS_N) return;
    for (int i = 0; i < PASS[pass].nevt; i++)
        fprintf(f, "cha %s slot%d ev=0x%02x um=0x%02x ext=0x%llx\n",
                PASS[pass].name, i, PASS[pass].evt[i].event,
                PASS[pass].evt[i].umask,
                (unsigned long long)PASS[pass].evt[i].umask_ext);
    for (int i = 0; i < CCR_IMC_EVTS; i++)
        fprintf(f, "imc slot%d %s ev=0x%02x um=0x%x\n", i, IMC_EVT[i].name,
                IMC_EVT[i].event, IMC_EVT[i].umask);
    for (int i = 0; i < CCR_M2M_EVTS; i++)
        fprintf(f, "m2m slot%d %s ev=0x%02x um=0x%x\n", i, M2M_EVT[i].name,
                M2M_EVT[i].event, M2M_EVT[i].umask);
    (void)m;
}

void ccr_pmon_close(ccr_pmon_t *m)
{
    if (!m) return;
    for (int s = 0; s < 2; s++) {
        if (m->imc[s]) plat_imc_close(m->imc[s]);
        if (m->m2m[s]) plat_imc_close(m->m2m[s]);
    }
    free(m);
}
