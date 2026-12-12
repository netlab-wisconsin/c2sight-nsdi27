/* tl_flows.c — the v1 flow table (plan Task 11, ds s3.9).
 *
 * Each chain below was traced from ONE bar of the breakdown audit figure, and
 * the bar is named in the flow's `sources`.  The segment names in the comments
 * are the buckets of doc/writing/plots/breakdown/hypothesis_segments.csv, so a
 * chain can be diffed against the figure segment by segment.
 *
 * Four rules the whole table follows:
 *   D6  a directory access is `dir_service` (0 ns, a CHA pipe stage) followed
 *       by `imc_read`/`imc_write`, so the DRAM time is booked at the iMC.
 *   D7  a far home's ingress TOR visit runs in PARALLEL with its directory
 *       read, and its completion service hangs off the join -- which is what
 *       makes R_home max(22,67)+30 = 97 rather than 119.
 *   D8  a device fill writes the home's in-memory directory only when the
 *       home is FAR and the fill takes ownership (E/M) -- tl_smoke block C,
 *       2026-09-08, cells C9/C10 vs C8: dir_lookup_snp 1.00 after an owned
 *       or wr-owned fill, floor after a shared one.  That is the engine
 *       switch dir_update_on_device_fill=2, not a flow node.
 *   D9  the SF / LLC / RSF lookups are 22 ns side strips beside the TOR pipe,
 *       joined before the response.
 *
 * Where the drawn chain and a modelling need disagree, the node carries
 * evidence "assumed" and says why. */
#include <string.h>
#include "tl_flows.h"

const char *const tl_where_name[TL_W_N] = {
    "dev", "link_d2h", "link_h2d", "req_cha", "home_cha", "home_imc",
    "upi_ls2rs", "upi_rs2ls", "ls_cha", "other_cha" };

const char *const tl_action_name[TL_ACTION_N] = {
    "tor_alloc_req", "tor_free_req", "tor_alloc_home", "tor_free_home",
    "sf_lookup", "sf_insert", "sf_update", "sf_remove",
    "dir_lookup", "dir_update", "imc_read", "imc_write",
    "llc_lookup", "llc_deposit", "llc_remove",
    "data_ready", "perm_ready", "dev_complete", "dev_invalidate",
    "tor_alloc_ipq", "tor_free_ipq", "sf_insert_or_update",
    "rsf_lookup", "rsf_insert", "rsf_remove" };

#define V(w, m, o, a, nx)          { TL_N_VISIT, (w), (m), (o), (a), (nx), -1, -1, NULL, NULL }
#define VA(w, m, o, a, nx, src)    { TL_N_VISIT, (w), (m), (o), (a), (nx), -1, -1, "assumed", (src) }
#define F(side, nx)                { TL_N_FORK, 0, NULL, NULL, 0, (nx), (side), -1, NULL, NULL }
#define J(id, nx)                  { TL_N_JOIN, 0, NULL, NULL, 0, (nx), -1, (id), NULL, NULL }

#define SRC_D11  "plan D11: the IP's own eviction / back-invalidation, chained from existing segments"
#define SRC_D9   "plan D9: the four lookups are 22 ns strips parallel with the TOR allocation"
#define SRC_D10  "plan D10: a partial-line NC write is WOWrInvF plus one RMW read"
#define SRC_RSF  "plan D9 + this file: the far RSF entry a fill created is removed when the line goes"

/* ======================================================================== */
/*  NEAR reads (home = LS = the device's own socket).                        */
/*  Bar "InterD RdShared" path 2:                                            */
/*    [hmc_rd 120 hmc_miss 80] link 45 | tor 22 | gdir 67 | comp 30 |        */
/*    link 45 | hmc_fill 125     -> model e2e 534, measured 540              */
/*  TOR: alloc at the ingress service start, free after comp -> 119 vs 111.6 */
/* ======================================================================== */

/* rdshared_near / rdown_near: a fill that leaves an SF entry behind. */
/* 2026-09-08 (tl_smoke Phase A/B, E1): the near home broadcasts an OSB snoop
 * on EVERY request it takes -- osb_bcst ~1.0, snoops_sent_all ~1.0 at the S1
 * home and tor_ins_ipq ~1.0 at the S0 CHA of the same index, on all four near
 * read cells and on the host-read control (log/track_less_trace_sim/
 * smoke_20260908_0618, smokeB_20260908_0731).  Nodes 15-17 are that snoop:
 * a UPI crossing, an IPQ entry at the other socket, and the crossing back,
 * forked at the requester's TOR visit.  It is NOT joined before the response:
 * the drawn path-2 chain (gdir 67 | comp 30) already reproduces the measured
 * 540 ns without an OSB leg, and a serial 32+22+32 = 86 ns snoop round trip
 * would overshoot it by ~19 ns -- the fitted memory leg is evidently the
 * critical one, with the snoop response landing inside it.  So the branch
 * dangles like wowrinvf_near's LLC strip: it books the far socket's IPQ entry
 * and its residency, which is what the main matrix's TOR demand counts, and
 * leaves the anchor latency where the breakdown put it. */
static const tl_node_t N_rd_near[] = {
 /*0*/ V(TL_W_DEV,      "dev_lookup",       "lookup",  0,                                   1),
 /*1*/ V(TL_W_LINK_D2H, "cxl_d2h",          "cross",   0,                                   2),
 /*2*/ F(8, 3),                                                    /* side A: SF lookup + insert */
 /*3*/ F(10, 4),                                                   /* side B: LLC lookup */
 /*4*/ V(TL_W_REQ_CHA,  "host_ingress",     "prq",     A_TOR_ALLOC_REQ,                     18),
 /*5*/ V(TL_W_HOME_CHA, "dir_service",      "lookup",  A_DIR_LOOKUP,                        6),
 /*6*/ V(TL_W_HOME_IMC, "imc_read",         "read",    A_IMC_READ,                          7),
 /*7*/ J(1, 11),                                                   /* main + side A */
 /*8*/ V(TL_W_LS_CHA,   "sf_service",       "lookup",  A_SF_LOOKUP,                         9),
 /*9*/ V(TL_W_LS_CHA,   "sf_service",       "insert",  A_SF_INSERT,                         7),
 /*10*/ V(TL_W_HOME_CHA, "llc_service",     "lookup",  A_LLC_LOOKUP,                        11),
 /*11*/ J(2, 12),                                                  /* (main+A) + side B */
 /*12*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_REQ,                      13),
 /*13*/ V(TL_W_LINK_H2D, "cxl_h2d",         "cross",   0,                                   14),
 /*14*/ V(TL_W_DEV,      "dev_install",     "install", A_DATA_READY | A_PERM_READY,         -1),
 /*15*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",      "cross",   0,                                   16),  /* OSB out */
 /*16*/ V(TL_W_OTHER_CHA, "host_ingress",   "ipq",     A_TOR_ALLOC_IPQ,                     17),  /* far IPQ entry */
 /*17*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",      "cross",   A_TOR_FREE_IPQ,                      -1),  /* response back (dangling) */
 /*18*/ F(15, 5),                                                  /* side C: the OSB snoop */
};
/* The LLC-hit variant: the home LLC already holds the line, so the directory
 * read and the DRAM read both disappear and the data returns with comp (D9). */
static const tl_node_t N_rd_near_llchit[] = {
 /*0*/ V(TL_W_DEV,      "dev_lookup",       "lookup",  0,                                   1),
 /*1*/ V(TL_W_LINK_D2H, "cxl_d2h",          "cross",   0,                                   2),
 /*2*/ F(6, 3),
 /*3*/ F(8, 4),
 /*4*/ V(TL_W_REQ_CHA,  "host_ingress",     "prq",     A_TOR_ALLOC_REQ,                     5),
 /*5*/ J(1, 9),
 /*6*/ V(TL_W_LS_CHA,   "sf_service",       "lookup",  A_SF_LOOKUP,                         7),
 /*7*/ V(TL_W_LS_CHA,   "sf_service",       "insert",  A_SF_INSERT,                         5),
 /*8*/ V(TL_W_HOME_CHA, "llc_service",      "lookup",  A_LLC_LOOKUP,                        9),
 /*9*/ J(2, 10),
 /*10*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_REQ,                      11),
 /*11*/ V(TL_W_LINK_H2D, "cxl_h2d",         "cross",   0,                                   12),
 /*12*/ V(TL_W_DEV,      "dev_install",     "install", A_DATA_READY | A_PERM_READY,         -1),
};

/* rdcurr_near: bar "InterD RdCurr" path 2, the same chain without hmc_fill.
 * NC: the line is looked up in the SF but never inserted, and nothing is
 * installed in the device -- the data is ready when it lands at the device. */
static const tl_node_t N_rdcurr_near[] = {
 /*0*/ V(TL_W_DEV,      "dev_lookup",       "lookup",  0,                                   1),
 /*1*/ V(TL_W_LINK_D2H, "cxl_d2h",          "cross",   0,                                   2),
 /*2*/ F(8, 3),
 /*3*/ F(9, 4),
 /*4*/ V(TL_W_REQ_CHA,  "host_ingress",     "prq",     A_TOR_ALLOC_REQ,                     16),
 /*5*/ V(TL_W_HOME_CHA, "dir_service",      "lookup",  A_DIR_LOOKUP,                        6),
 /*6*/ V(TL_W_HOME_IMC, "imc_read",         "read",    A_IMC_READ,                          7),
 /*7*/ J(1, 10),
 /*8*/ V(TL_W_LS_CHA,   "sf_service",       "lookup",  A_SF_LOOKUP,                         7),
 /*9*/ V(TL_W_HOME_CHA, "llc_service",      "lookup",  A_LLC_LOOKUP,                        10),
 /*10*/ J(2, 11),
 /*11*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_REQ,                      12),
 /*12*/ V(TL_W_LINK_H2D, "cxl_h2d",         "cross",   A_DATA_READY,                        -1),
 /*13*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",      "cross",   0,                                   14),  /* OSB (E1), dangling like N_rd_near */
 /*14*/ V(TL_W_OTHER_CHA, "host_ingress",   "ipq",     A_TOR_ALLOC_IPQ,                     15),
 /*15*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",      "cross",   A_TOR_FREE_IPQ,                      -1),
 /*16*/ F(13, 5),
};
static const tl_node_t N_rdcurr_near_llchit[] = {
 /*0*/ V(TL_W_DEV,      "dev_lookup",       "lookup",  0,                                   1),
 /*1*/ V(TL_W_LINK_D2H, "cxl_d2h",          "cross",   0,                                   2),
 /*2*/ F(6, 3),
 /*3*/ F(7, 4),
 /*4*/ V(TL_W_REQ_CHA,  "host_ingress",     "prq",     A_TOR_ALLOC_REQ,                     5),
 /*5*/ J(1, 8),
 /*6*/ V(TL_W_LS_CHA,   "sf_service",       "lookup",  A_SF_LOOKUP,                         5),
 /*7*/ V(TL_W_HOME_CHA, "llc_service",      "lookup",  A_LLC_LOOKUP,                        8),
 /*8*/ J(2, 9),
 /*9*/ V(TL_W_HOME_CHA, "response_service", "comp",    A_TOR_FREE_REQ,                      10),
 /*10*/ V(TL_W_LINK_H2D, "cxl_h2d",         "cross",   A_DATA_READY,                        -1),
};

/* rdownnodata_near, 2026-09-08 (tl_smoke Phase A finding 3, cell A4): the
 * near no-data ownership grant reads NEITHER the directory NOR memory --
 * dir_lookup 0.01/op where rdshared_near / rdown_near on the same home read
 * 1.01 -- and the machine grants it EARLY: e2e 477 is 63 ns under the near
 * read's 540, which leaves ~10 ns of serial home service between the TOR
 * visit and comp, while the entry's residency (98.8) is ~47 ns longer than
 * that.  That is the FastGO the WOWrInvF breakdown recorded (GO on an SF
 * miss before the snoop resolves, the entry held until it does): comp
 * follows the TOR visit directly, and the request's entry is freed by the
 * OSB snoop's return, on the branch that dangles past the completion.
 * A serial OSB (comp after the snoop response) was tried first and lands
 * +77.6 ns / +40.4 ns -- worse than the old chain; the record is in the
 * results document.  On an S hit this is an upgrade, hence SF
 * insert-or-update; the LLC strip joins before comp as everywhere else. */
static const tl_node_t N_rdnodata_near[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup",  0,                                  1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",   0,                                  2),
 /*2*/ F(9, 3),                                     /* side A: SF lookup + insert-or-update, then LLC lookup */
 /*3*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",     A_TOR_ALLOC_REQ,                    4),
 /*4*/ F(12, 5),                                    /* side B: the OSB snoop; main: straight to comp (FastGO) */
 /*5*/ J(1, 6),                                     /* main + side A */
 /*6*/ V(TL_W_HOME_CHA,  "response_service", "comp",    0,                                  7),   /* the early GO; the entry stays */
 /*7*/ V(TL_W_LINK_H2D,  "cxl_h2d",          "cross",   0,                                  8),
 /*8*/ VA(TL_W_DEV,      "dev_install",      "install", A_PERM_READY,                       -1,
           "assumed: a no-data grant still pays the device install pipeline"),
 /*9*/ V(TL_W_LS_CHA,    "sf_service",       "lookup",  A_SF_LOOKUP,                        10),
 /*10*/ V(TL_W_LS_CHA,   "sf_service",       "insert",  A_SF_INSERT_OR_UPDATE,              11),
 /*11*/ V(TL_W_HOME_CHA, "llc_service",      "lookup",  A_LLC_LOOKUP,                       5),
 /*12*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",       "cross",   0,                                  13),  /* OSB out */
 /*13*/ V(TL_W_OTHER_CHA, "host_ingress",    "ipq",     A_TOR_ALLOC_IPQ,                    14),
 /*14*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",   A_TOR_FREE_IPQ | A_TOR_FREE_REQ,    -1),  /* the response frees BOTH entries; dangles past the grant */
};
static const tl_node_t N_rdnodata_near_llchit[] = {
 /*0*/ V(TL_W_DEV,      "dev_lookup",       "lookup",  0,                                   1),
 /*1*/ V(TL_W_LINK_D2H, "cxl_d2h",          "cross",   0,                                   2),
 /*2*/ F(6, 3),
 /*3*/ F(8, 4),
 /*4*/ V(TL_W_REQ_CHA,  "host_ingress",     "prq",     A_TOR_ALLOC_REQ,                     5),
 /*5*/ J(1, 9),
 /*6*/ V(TL_W_LS_CHA,   "sf_service",       "lookup",  A_SF_LOOKUP,                         7),
 /*7*/ V(TL_W_LS_CHA,   "sf_service",       "insert",  A_SF_INSERT_OR_UPDATE,               5),
 /*8*/ V(TL_W_HOME_CHA, "llc_service",      "lookup",  A_LLC_LOOKUP,                        9),
 /*9*/ J(2, 10),
 /*10*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_REQ,                      11),
 /*11*/ V(TL_W_LINK_H2D, "cxl_h2d",         "cross",   0,                                   12),
 /*12*/ VA(TL_W_DEV,     "dev_install",     "install", A_PERM_READY,                        -1,
           "assumed: a no-data grant still pays the device install pipeline"),
};

/* ======================================================================== */
/*  FAR reads (home = RS).  Bar "InterC/D RdShared" path 4:                  */
/*    crit   [hmc_rd hmc_miss] link 45 | tor 22 | upi 32 | gdir 67 |         */
/*           upi 32 | data_fwd 15 | link 45 | hmc_fill 125   -> 583 vs 592   */
/*    hidden tor 22 | comp 30, forked at the home  (D7)                      */
/*  R_req  22+32+67+32+15 = 168 vs 162 ; R_home max(22,67)+30 = 97 vs 102.6  */
/* ======================================================================== */

static const tl_node_t N_rd_far[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(16, 3),                                    /* side A: LS SF lookup + insert  -> J1 */
 /*3*/ F(18, 4),                                    /* side B: LS LLC lookup          -> J2 */
 /*4*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     5),
 /*5*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   6),
 /*6*/ F(19, 7),                                    /* side C: RS ingress rrq         -> J3 */
 /*7*/ F(20, 8),                                    /* side D: RS LLC lookup          -> J4 */
 /*8*/ F(21, 9),                                    /* side E: RS RSF lookup + insert -> J5 */
 /*9*/ V(TL_W_HOME_CHA,  "dir_service",      "lookup", A_DIR_LOOKUP,                        10),
 /*10*/ V(TL_W_HOME_IMC, "imc_read",         "read",   A_IMC_READ,                          11),
 /*11*/ J(3, 12),
 /*12*/ J(4, 13),
 /*13*/ J(5, 14),
 /*14*/ F(23, 15),                                  /* side F: RS comp, off the return path */
 /*15*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",  0,                                   24),
 /*16*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         17),
 /*17*/ V(TL_W_LS_CHA,   "sf_service",       "insert", A_SF_INSERT,                         24),
 /*18*/ V(TL_W_REQ_CHA,  "llc_service",      "lookup", A_LLC_LOOKUP,                        25),
 /*19*/ V(TL_W_HOME_CHA, "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    11),
 /*20*/ V(TL_W_HOME_CHA, "llc_service",      "lookup", A_LLC_LOOKUP,                        12),
 /*21*/ V(TL_W_HOME_CHA, "rsf_service",      "lookup", A_RSF_LOOKUP,                        22),
 /*22*/ V(TL_W_HOME_CHA, "rsf_service",      "insert", A_RSF_INSERT,                        13),
 /*23*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_HOME,                     -1),
 /*24*/ J(1, 25),
 /*25*/ J(2, 26),
 /*26*/ V(TL_W_REQ_CHA,  "data_fwd",         "fwd",    A_TOR_FREE_REQ,                      27),
 /*27*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   28),
 /*28*/ V(TL_W_DEV,      "dev_install",      "install", A_DATA_READY | A_PERM_READY,        -1),
};
static const tl_node_t N_rd_far_llchit[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(14, 3),
 /*3*/ F(16, 4),
 /*4*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     5),
 /*5*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   6),
 /*6*/ F(17, 7),
 /*7*/ F(18, 8),
 /*8*/ F(19, 9),
 /*9*/ J(3, 10),
 /*10*/ J(4, 11),
 /*11*/ J(5, 12),
 /*12*/ F(21, 13),
 /*13*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",  0,                                   22),
 /*14*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         15),
 /*15*/ V(TL_W_LS_CHA,   "sf_service",       "insert", A_SF_INSERT,                         22),
 /*16*/ V(TL_W_REQ_CHA,  "llc_service",      "lookup", A_LLC_LOOKUP,                        23),
 /*17*/ V(TL_W_HOME_CHA, "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    9),
 /*18*/ V(TL_W_HOME_CHA, "llc_service",      "lookup", A_LLC_LOOKUP,                        10),
 /*19*/ V(TL_W_HOME_CHA, "rsf_service",      "lookup", A_RSF_LOOKUP,                        20),
 /*20*/ V(TL_W_HOME_CHA, "rsf_service",      "insert", A_RSF_INSERT,                        11),
 /*21*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_HOME,                     -1),
 /*22*/ J(1, 23),
 /*23*/ J(2, 24),
 /*24*/ V(TL_W_REQ_CHA,  "data_fwd",         "fwd",    A_TOR_FREE_REQ,                      25),
 /*25*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   26),
 /*26*/ V(TL_W_DEV,      "dev_install",      "install", A_DATA_READY | A_PERM_READY,        -1),
};

/* rdcurr_far: bar "InterC/D RdCurr" path 4 -- no SF insert, no RSF insert,
 * no device install. */
static const tl_node_t N_rdcurr_far[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(15, 3),
 /*3*/ F(16, 4),
 /*4*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     5),
 /*5*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   6),
 /*6*/ F(17, 7),
 /*7*/ F(18, 8),
 /*8*/ F(19, 9),
 /*9*/ V(TL_W_HOME_CHA,  "dir_service",      "lookup", A_DIR_LOOKUP,                        10),
 /*10*/ V(TL_W_HOME_IMC, "imc_read",         "read",   A_IMC_READ,                          11),
 /*11*/ J(3, 12),
 /*12*/ J(4, 13),
 /*13*/ J(5, 14),
 /*14*/ F(20, 21),
 /*15*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         22),
 /*16*/ V(TL_W_REQ_CHA,  "llc_service",      "lookup", A_LLC_LOOKUP,                        23),
 /*17*/ V(TL_W_HOME_CHA, "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    11),
 /*18*/ V(TL_W_HOME_CHA, "llc_service",      "lookup", A_LLC_LOOKUP,                        12),
 /*19*/ V(TL_W_HOME_CHA, "rsf_service",      "lookup", A_RSF_LOOKUP,                        13),
 /*20*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_HOME,                     -1),
 /*21*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",  0,                                   22),
 /*22*/ J(1, 23),
 /*23*/ J(2, 24),
 /*24*/ V(TL_W_REQ_CHA,  "data_fwd",         "fwd",    A_TOR_FREE_REQ,                      25),
 /*25*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  A_DATA_READY,                        -1),
};
static const tl_node_t N_rdcurr_far_llchit[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(13, 3),
 /*3*/ F(14, 4),
 /*4*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     5),
 /*5*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   6),
 /*6*/ F(15, 7),
 /*7*/ F(16, 8),
 /*8*/ F(17, 9),
 /*9*/ J(3, 10),
 /*10*/ J(4, 11),
 /*11*/ J(5, 12),
 /*12*/ F(18, 19),
 /*13*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         20),
 /*14*/ V(TL_W_REQ_CHA,  "llc_service",      "lookup", A_LLC_LOOKUP,                        21),
 /*15*/ V(TL_W_HOME_CHA, "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    9),
 /*16*/ V(TL_W_HOME_CHA, "llc_service",      "lookup", A_LLC_LOOKUP,                        10),
 /*17*/ V(TL_W_HOME_CHA, "rsf_service",      "lookup", A_RSF_LOOKUP,                        11),
 /*18*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_HOME,                     -1),
 /*19*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",  0,                                   20),
 /*20*/ J(1, 21),
 /*21*/ J(2, 22),
 /*22*/ V(TL_W_REQ_CHA,  "data_fwd",         "fwd",    A_TOR_FREE_REQ,                      23),
 /*23*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  A_DATA_READY,                        -1),
};

/* rdownnodata_far: N_rd_far with an insert-or-update and no data. */
/* rdownnodata_far: the far no-data ownership grant.  hypothesis_provenance's
 * "path 4 NC Push" rule applies here, not the D7 data-bar fork: "an ownership
 * request without data gets no early memory read and no return from the memory
 * controller -- the far CHA's pass, its directory read and its completion are
 * serial".  That is what itomwr_far does, and it is what the measured
 * R_home 123.2 ns says (22 + 67 + 30 = 119, not max(22,67) + 30 = 97). */
static const tl_node_t N_rdnodata_far[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(14, 3),                                    /* side A: LS SF lookup + insert-or-update */
 /*3*/ F(16, 4),                                    /* side B: LS LLC lookup */
 /*4*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     5),
 /*5*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   6),
 /*6*/ F(17, 7),                                    /* side C: RS LLC lookup */
 /*7*/ F(18, 8),                                    /* side D: RS RSF lookup + insert */
 /*8*/ V(TL_W_HOME_CHA,  "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    9),
 /*9*/ V(TL_W_HOME_CHA,  "dir_service",      "lookup", A_DIR_LOOKUP,                        10),
 /*10*/ V(TL_W_HOME_IMC, "imc_read",         "read",   A_IMC_READ,                          11),
 /*11*/ J(3, 12),
 /*12*/ J(4, 13),
 /*13*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_HOME,                     21),
 /*14*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         15),
 /*15*/ V(TL_W_LS_CHA,   "sf_service",       "insert", A_SF_INSERT_OR_UPDATE,               23),
 /*16*/ V(TL_W_REQ_CHA,  "llc_service",      "lookup", A_LLC_LOOKUP,                        24),
 /*17*/ V(TL_W_HOME_CHA, "llc_service",      "lookup", A_LLC_LOOKUP,                        11),
 /*18*/ V(TL_W_HOME_CHA, "rsf_service",      "lookup", A_RSF_LOOKUP,                        19),
 /*19*/ V(TL_W_HOME_CHA, "rsf_service",      "insert", A_RSF_INSERT,                        12),
 /*20*/ V(TL_W_REQ_CHA,  "data_fwd",         "fwd",    A_TOR_FREE_REQ,                      25),
 /*21*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",  0,                                   23),
 /*22*/ VA(TL_W_DEV,     "dev_install",      "install", A_PERM_READY,                       -1,
           "assumed: a no-data grant still pays the device install pipeline"),
 /*23*/ J(1, 24),
 /*24*/ J(2, 20),
 /*25*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   22),
};

/* The LLC-hit variant of the same: the home already holds the line, so the
 * directory read and the DRAM read go and the grant returns with comp. */
static const tl_node_t N_rdnodata_far_llchit[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(12, 3),
 /*3*/ F(14, 4),
 /*4*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     5),
 /*5*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   6),
 /*6*/ F(15, 7),
 /*7*/ F(16, 8),
 /*8*/ V(TL_W_HOME_CHA,  "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    9),
 /*9*/ J(3, 10),
 /*10*/ J(4, 11),
 /*11*/ V(TL_W_HOME_CHA, "response_service", "comp",   A_TOR_FREE_HOME,                     19),
 /*12*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         13),
 /*13*/ V(TL_W_LS_CHA,   "sf_service",       "insert", A_SF_INSERT_OR_UPDATE,               21),
 /*14*/ V(TL_W_REQ_CHA,  "llc_service",      "lookup", A_LLC_LOOKUP,                        22),
 /*15*/ V(TL_W_HOME_CHA, "llc_service",      "lookup", A_LLC_LOOKUP,                        9),
 /*16*/ V(TL_W_HOME_CHA, "rsf_service",      "lookup", A_RSF_LOOKUP,                        17),
 /*17*/ V(TL_W_HOME_CHA, "rsf_service",      "insert", A_RSF_INSERT,                        10),
 /*18*/ V(TL_W_REQ_CHA,  "data_fwd",         "fwd",    A_TOR_FREE_REQ,                      23),
 /*19*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",  0,                                   21),
 /*20*/ VA(TL_W_DEV,     "dev_install",      "install", A_PERM_READY,                       -1,
           "assumed: a no-data grant still pays the device install pipeline"),
 /*21*/ J(1, 22),
 /*22*/ J(2, 18),
 /*23*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   20),
};

/* ======================================================================== */
/*  NC writes.  Bar "InterD WOWrInvF" path 2:                                */
/*    crit           link 45 | tor 22 | upi 32 | tor 22 | upi 32 | comp 30 | */
/*                   mem_wr 30 | link 45 | extcmp 20   -> 478 vs 485         */
/*    hidden         link 45 | push 56 | link 45  (the WritePull), forked    */
/*                   after the ingress and joined before the memory write    */
/*  The upi | tor | upi in the middle is the OSB broadcast snoop of the      */
/*  other socket (ntw_breakdown: NT snoop = OSB.BCST, 1/op).                 */
/*  No directory READ (nt_store_reads_no_directory): the data write carries  */
/*  the directory bits, so dir_update and imc_write are ONE iMC write.       */
/*  R_req = 22+32+22+32+30+30 = 168 vs 156.5.                                */
/* ======================================================================== */

static const tl_node_t N_wowrinvf_near[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(13, 3),                                    /* side: SF lookup then LLC lookup (dangling) */
 /*3*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     4),
 /*4*/ F(14, 5),                                    /* side: the WritePull */
 /*5*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   6),
 /*6*/ V(TL_W_OTHER_CHA, "host_ingress",     "ipq",    A_TOR_ALLOC_IPQ,                     7),
 /*7*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",        "cross",  A_TOR_FREE_IPQ,                      8),
 /*8*/ V(TL_W_HOME_CHA,  "response_service", "comp",   0,                                   9),
 /*9*/ J(2, 10),
 /*10*/ V(TL_W_HOME_IMC, "imc_write",        "write",  A_IMC_WRITE | A_DIR_UPDATE | A_TOR_FREE_REQ, 11),
 /*11*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   12),
 /*12*/ V(TL_W_DEV,      "extcmp",           "extcmp", A_DEV_COMPLETE,                      -1),
 /*13*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         17),
 /*14*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   18),
 /*15*/ V(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   19),
 /*16*/ V(TL_W_DEV,      "dev_push",         "push",   0,                                   19),
 /*17*/ VA(TL_W_HOME_CHA, "llc_service",     "lookup", A_LLC_LOOKUP | A_LLC_REMOVE,         -1,
           "D9 + assumed: every request looks the LLC up; a write-through to DRAM kills the LLC copy"),
 /*18*/ F(16, 15),                                  /* the push is a `beside_hidden` leg: it runs
                                                     * BESIDE the return link, not after it, so the
                                                     * pull costs 45 + max(45, 56) = 101, not 146 */
 /*19*/ J(3, 9),
};
/* WOWrInv (partial line) = WOWrInvF plus one RMW read before the write (D10). */
static const tl_node_t N_wowrinv_near[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(14, 3),
 /*3*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     4),
 /*4*/ F(15, 5),
 /*5*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   6),
 /*6*/ V(TL_W_OTHER_CHA, "host_ingress",     "ipq",    A_TOR_ALLOC_IPQ,                     7),
 /*7*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",        "cross",  A_TOR_FREE_IPQ,                      8),
 /*8*/ V(TL_W_HOME_CHA,  "response_service", "comp",   0,                                   9),
 /*9*/ J(2, 10),
 /*10*/ VA(TL_W_HOME_IMC, "imc_read",        "read",   A_IMC_READ,                          11, SRC_D10),
 /*11*/ V(TL_W_HOME_IMC, "imc_write",        "write",  A_IMC_WRITE | A_DIR_UPDATE | A_TOR_FREE_REQ, 12),
 /*12*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   13),
 /*13*/ V(TL_W_DEV,      "extcmp",           "extcmp", A_DEV_COMPLETE,                      -1),
 /*14*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         18),
 /*15*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   19),
 /*16*/ V(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   20),
 /*17*/ V(TL_W_DEV,      "dev_push",         "push",   0,                                   20),
 /*18*/ VA(TL_W_HOME_CHA, "llc_service",     "lookup", A_LLC_LOOKUP | A_LLC_REMOVE,         -1,
           "D9 + assumed: every request looks the LLC up; a write-through to DRAM kills the LLC copy"),
 /*19*/ F(17, 16),                                  /* push beside the return link */
 /*20*/ J(3, 9),
};

/* Bar "InterC/D WOWrInvF" path 4 -- fifteen segments:
 *   link 45 | tor 22 | upi 32 | tor 22 | upi 32 | comp 30 | upi 32 | tor 22 |
 *   mem_wr 30 | upi 32 | comp 30 | link 45 | extcmp 20        R_req 284 vs 278.6
 * There is NO OSB snoop here: with the home on RS the two `upi | tor | upi`
 * legs are both trips to the HOME, not a broadcast to the other socket.
 * The home tracker is booked on the SECOND RS visit only -- R_home 22+30 = 52
 * against a measured 10.7, which Task 15 reports as a known residual. */
static const tl_node_t N_wowrinvf_far[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(16, 3),
 /*3*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     22),
 /*4*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   5),
 /*5*/ VA(TL_W_HOME_CHA, "host_ingress",     "rrq",    0,                                   7,
          "assumed: the first home visit books no tracker -- measured R_home is 10.7 ns"),
 /*6*/ J(3, 11),                                    /* the two legs of the pull */
 /*7*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",        "cross",  0,                                   8),
 /*8*/ V(TL_W_REQ_CHA,   "response_service", "comp",   0,                                   9),
 /*9*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   10),
 /*10*/ V(TL_W_HOME_CHA, "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    11),
 /*11*/ J(2, 12),
 /*12*/ V(TL_W_HOME_IMC, "imc_write",        "write",  A_IMC_WRITE | A_DIR_UPDATE | A_TOR_FREE_HOME, 13),
 /*13*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",  0,                                   14),
 /*14*/ V(TL_W_REQ_CHA,  "response_service", "comp",   A_TOR_FREE_REQ,                      15),
 /*15*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   20),
 /*16*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         21),
 /*17*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   23),
 /*18*/ V(TL_W_DEV,      "dev_push",         "push",   0,                                   6),
 /*19*/ V(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   6),
 /*20*/ V(TL_W_DEV,      "extcmp",           "extcmp", A_DEV_COMPLETE,                      -1),
 /*21*/ VA(TL_W_HOME_CHA, "llc_service",     "lookup", A_LLC_LOOKUP | A_LLC_REMOVE,         -1,
           "D9 + assumed: every request looks the LLC up; a write-through to DRAM kills the LLC copy"),
 /*22*/ F(17, 4),                                   /* fork_after=4 in the figure: the pull leaves
                                                     * from the REQUESTER's own TOR visit */
 /*23*/ F(18, 19),                                  /* push beside the return link */
};
static const tl_node_t N_wowrinv_far[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(17, 3),
 /*3*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     23),
 /*4*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   5),
 /*5*/ VA(TL_W_HOME_CHA, "host_ingress",     "rrq",    0,                                   7,
          "assumed: the first home visit books no tracker -- measured R_home is 10.7 ns"),
 /*6*/ J(3, 11),
 /*7*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",        "cross",  0,                                   8),
 /*8*/ V(TL_W_REQ_CHA,   "response_service", "comp",   0,                                   9),
 /*9*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   10),
 /*10*/ V(TL_W_HOME_CHA, "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    11),
 /*11*/ J(2, 12),
 /*12*/ VA(TL_W_HOME_IMC, "imc_read",        "read",   A_IMC_READ,                          13, SRC_D10),
 /*13*/ V(TL_W_HOME_IMC, "imc_write",        "write",  A_IMC_WRITE | A_DIR_UPDATE | A_TOR_FREE_HOME, 14),
 /*14*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",  0,                                   15),
 /*15*/ V(TL_W_REQ_CHA,  "response_service", "comp",   A_TOR_FREE_REQ,                      16),
 /*16*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   21),
 /*17*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         22),
 /*18*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   24),
 /*19*/ V(TL_W_DEV,      "dev_push",         "push",   0,                                   6),
 /*20*/ V(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   6),
 /*21*/ V(TL_W_DEV,      "extcmp",           "extcmp", A_DEV_COMPLETE,                      -1),
 /*22*/ VA(TL_W_HOME_CHA, "llc_service",     "lookup", A_LLC_LOOKUP | A_LLC_REMOVE,         -1,
           "D9 + assumed: every request looks the LLC up; a write-through to DRAM kills the LLC copy"),
 /*23*/ F(18, 4),                                   /* fork_after=4: from the requester's own TOR */
 /*24*/ F(19, 20),                                  /* push beside the return link */
};

/* ======================================================================== */
/*  ItoMWr -- the nc_push write policy (--nc-push only).                     */
/*  Bar "InterD ItoMWr" path 2:                                             */
/*    link 45 | tor 22 | upi 32 | tor 22 | upi 32 | comp 30 | link 45 | push 56 */
/*  Bar "InterC/D ItoMWr" path 4:                                           */
/*    link 45 | tor 22 | upi 32 | tor 22 | gdir 67 | comp 30 | upi 32 |      */
/*    data_fwd 15 | link 45 | push 56      R_home 22+67+30 = 119 vs 122.8    */
/*  The pushed line lands in the LS LLC in M (device_evict_destination s2).  */
/* ======================================================================== */

static const tl_node_t N_itomwr_near[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(10, 3),
 /*3*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     4),
 /*4*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   5),
 /*5*/ V(TL_W_OTHER_CHA, "host_ingress",     "ipq",    A_TOR_ALLOC_IPQ,                     6),
 /*6*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",        "cross",  A_TOR_FREE_IPQ,                      7),
 /*7*/ V(TL_W_HOME_CHA,  "response_service", "comp",   A_TOR_FREE_REQ,                      8),
 /*8*/ V(TL_W_LINK_H2D,  "cxl_h2d",          "cross",  0,                                   9),
 /*9*/ V(TL_W_DEV,       "dev_push",         "push",   A_DEV_COMPLETE,                      12),
 /*10*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         11),
 /*11*/ V(TL_W_LS_CHA,   "llc_service",      "lookup", A_LLC_LOOKUP,                        -1),
 /*12*/ VA(TL_W_LS_CHA,  "llc_service",      "deposit", A_LLC_DEPOSIT,                      -1,
           "device_evict_destination s2: an ItoMWr push lands in the device socket's LLC, in M"),
};
static const tl_node_t N_itomwr_far[] = {
 /*0*/ V(TL_W_DEV,       "dev_lookup",       "lookup", 0,                                   1),
 /*1*/ V(TL_W_LINK_D2H,  "cxl_d2h",          "cross",  0,                                   2),
 /*2*/ F(13, 3),
 /*3*/ V(TL_W_REQ_CHA,   "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     4),
 /*4*/ V(TL_W_UPI_LS2RS, "upi_ls2rs",        "cross",  0,                                   5),
 /*5*/ V(TL_W_HOME_CHA,  "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    6),
 /*6*/ V(TL_W_HOME_CHA,  "dir_service",      "lookup", A_DIR_LOOKUP,                        7),
 /*7*/ V(TL_W_HOME_IMC,  "imc_read",         "read",   A_IMC_READ,                          8),
 /*8*/ V(TL_W_HOME_CHA,  "response_service", "comp",   A_TOR_FREE_HOME,                     9),
 /*9*/ V(TL_W_UPI_RS2LS, "upi_rs2ls",        "cross",  0,                                   10),
 /*10*/ V(TL_W_REQ_CHA,  "data_fwd",         "fwd",    A_TOR_FREE_REQ,                      11),
 /*11*/ V(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   12),
 /*12*/ V(TL_W_DEV,      "dev_push",         "push",   A_DEV_COMPLETE,                      15),
 /*13*/ V(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         14),
 /*14*/ V(TL_W_LS_CHA,   "llc_service",      "lookup", A_LLC_LOOKUP,                        -1),
 /*15*/ VA(TL_W_LS_CHA,  "llc_service",      "deposit", A_LLC_DEPOSIT,                      -1,
           "device_evict_destination s2: an ItoMWr push lands in the device socket's LLC, in M"),
};

/* ======================================================================== */
/*  Eviction, recall and LLC writeback.                                      */
/*  These have NO breakdown bar: D11 says to follow the IP's own behaviour,  */
/*  keyed on the victim's state, and to build the chain out of segments that */
/*  are already measured elsewhere (link 45, tor 22, sf 22, comp 30,         */
/*  mem_wr 30, push 56, llc deposit 22).  Every node is therefore `assumed`. */
/*                                                                           */
/*  Destinations come from device_evict_destination.md:                      */
/*    S victim -> CleanEvictNoData, no host copy survives                    */
/*    E victim -> CleanEvict,  the device socket's LLC, in E (near AND far)  */
/*    M victim -> DirtyEvict,  the device socket's LLC in M when the home is */
/*                near; DRAM when the home is far (that doc, s5)             */
/* ======================================================================== */

static const tl_node_t N_cleanevictnodata_near[] = {
 /*0*/ VA(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   1, SRC_D11),
 /*1*/ F(5, 2),
 /*2*/ VA(TL_W_REQ_CHA,  "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     3, SRC_D11),
 /*3*/ J(1, 4),
 /*4*/ VA(TL_W_REQ_CHA,  "response_service", "comp",   A_TOR_FREE_REQ,                      7, SRC_D11),
 /*5*/ VA(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         6, SRC_D11),
 /*6*/ VA(TL_W_LS_CHA,   "sf_service",       "remove", A_SF_REMOVE,                         3, SRC_D11),
 /*7*/ VA(TL_W_LINK_H2D, "cxl_h2d",          "cross",  A_DEV_COMPLETE,                      -1, SRC_D11),
};
static const tl_node_t N_cleanevictnodata_far[] = {
 /*0*/ VA(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   1, SRC_D11),
 /*1*/ F(5, 2),
 /*2*/ VA(TL_W_REQ_CHA,  "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     3, SRC_D11),
 /*3*/ J(1, 4),
 /*4*/ VA(TL_W_REQ_CHA,  "response_service", "comp",   A_TOR_FREE_REQ,                      7, SRC_D11),
 /*5*/ VA(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         6, SRC_D11),
 /*6*/ VA(TL_W_LS_CHA,   "sf_service",       "remove", A_SF_REMOVE,                         3, SRC_D11),
 /*7*/ VA(TL_W_LINK_H2D, "cxl_h2d",          "cross",  A_DEV_COMPLETE,                      8, SRC_D11),
 /*8*/ VA(TL_W_UPI_LS2RS, "upi_ls2rs",       "cross",  0,                                   9, SRC_RSF),
 /*9*/ VA(TL_W_HOME_CHA, "rsf_service",      "remove", A_RSF_REMOVE,                        -1, SRC_RSF),
};

/* CleanEvict / DirtyEvict with a NEAR home: the data rides a WritePull and is
 * deposited in the device socket's LLC.  The engine sets the deposit's dirty
 * bit from the opcode, so DirtyEvict near reuses this chain. */
static const tl_node_t N_evict_data_near[] = {
 /*0*/ VA(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   1, SRC_D11),
 /*1*/ F(9, 2),                                     /* side A: SF lookup + remove */
 /*2*/ VA(TL_W_REQ_CHA,  "host_ingress",     "prq",   A_TOR_ALLOC_REQ,                      3, SRC_D11),
 /*3*/ F(11, 4),                                    /* side B: the WritePull */
 /*4*/ J(2, 5),
 /*5*/ VA(TL_W_LS_CHA,   "llc_service",      "lookup", A_LLC_LOOKUP,                        6, SRC_D11),
 /*6*/ VA(TL_W_LS_CHA,   "llc_service",      "deposit", A_LLC_DEPOSIT,                      7, SRC_D11),
 /*7*/ J(1, 8),
 /*8*/ VA(TL_W_REQ_CHA,  "response_service", "comp",   A_TOR_FREE_REQ,                      14, SRC_D11),
 /*9*/ VA(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         10, SRC_D11),
 /*10*/ VA(TL_W_LS_CHA,  "sf_service",       "remove", A_SF_REMOVE,                         7, SRC_D11),
 /*11*/ VA(TL_W_LINK_H2D, "cxl_h2d",         "cross",  0,                                   12, SRC_D11),
 /*12*/ VA(TL_W_DEV,     "dev_push",         "push",   0,                                   13, SRC_D11),
 /*13*/ VA(TL_W_LINK_D2H, "cxl_d2h",         "cross",  0,                                   4, SRC_D11),
 /*14*/ VA(TL_W_LINK_H2D, "cxl_h2d",         "cross",  A_DEV_COMPLETE,                      -1, SRC_D11),
};
/* CleanEvict with a FAR home: still the device socket's LLC (that doc, s5:
 * "the clean E victim still ends up in a host LLC with a far home"), plus the
 * posted RSF removal at the home. */
static const tl_node_t N_cleanevict_far[] = {
 /*0*/ VA(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   1, SRC_D11),
 /*1*/ F(9, 2),
 /*2*/ VA(TL_W_REQ_CHA,  "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     3, SRC_D11),
 /*3*/ F(11, 4),
 /*4*/ J(2, 5),
 /*5*/ VA(TL_W_LS_CHA,   "llc_service",      "lookup", A_LLC_LOOKUP,                        6, SRC_D11),
 /*6*/ VA(TL_W_LS_CHA,   "llc_service",      "deposit", A_LLC_DEPOSIT,                      7, SRC_D11),
 /*7*/ J(1, 8),
 /*8*/ VA(TL_W_REQ_CHA,  "response_service", "comp",   A_TOR_FREE_REQ,                      14, SRC_D11),
 /*9*/ VA(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         10, SRC_D11),
 /*10*/ VA(TL_W_LS_CHA,  "sf_service",       "remove", A_SF_REMOVE,                         7, SRC_D11),
 /*11*/ VA(TL_W_LINK_H2D, "cxl_h2d",         "cross",  0,                                   12, SRC_D11),
 /*12*/ VA(TL_W_DEV,     "dev_push",         "push",   0,                                   13, SRC_D11),
 /*13*/ VA(TL_W_LINK_D2H, "cxl_d2h",         "cross",  0,                                   4, SRC_D11),
 /*14*/ VA(TL_W_LINK_H2D, "cxl_h2d",         "cross",  A_DEV_COMPLETE,                      15, SRC_D11),
 /*15*/ VA(TL_W_UPI_LS2RS, "upi_ls2rs",      "cross",  0,                                   16, SRC_RSF),
 /*16*/ VA(TL_W_HOME_CHA, "rsf_service",     "remove", A_RSF_REMOVE,                        -1, SRC_RSF),
};
/* DirtyEvict with a FAR home: straight to DRAM, no host LLC copy.  One iMC
 * write carries the data and the directory bits (ds s3.9 "one write, counted
 * once").  NOTE for review: device_evict_destination.md s5 measured 1.96 CAS
 * writes and 0.98 CAS reads per far dirty eviction -- one data writeback plus
 * a data-less directory update -- so this single node under-counts the far
 * dirty path's memory traffic. */
static const tl_node_t N_dirtyevict_far[] = {
 /*0*/ VA(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   1, SRC_D11),
 /*1*/ F(10, 2),
 /*2*/ VA(TL_W_REQ_CHA,  "host_ingress",     "prq",    A_TOR_ALLOC_REQ,                     3, SRC_D11),
 /*3*/ F(12, 4),
 /*4*/ J(2, 5),
 /*5*/ VA(TL_W_UPI_LS2RS, "upi_ls2rs",       "cross",  0,                                   6, SRC_D11),
 /*6*/ VA(TL_W_HOME_CHA, "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    7, SRC_D11),
 /*7*/ VA(TL_W_HOME_IMC, "imc_write",        "write",  A_IMC_WRITE | A_DIR_UPDATE | A_TOR_FREE_HOME, 8, SRC_D11),
 /*8*/ VA(TL_W_UPI_RS2LS, "upi_rs2ls",       "cross",  0,                                   9, SRC_D11),
 /*9*/ J(1, 15),
 /*10*/ VA(TL_W_LS_CHA,  "sf_service",       "lookup", A_SF_LOOKUP,                         11, SRC_D11),
 /*11*/ VA(TL_W_LS_CHA,  "sf_service",       "remove", A_SF_REMOVE,                         9, SRC_D11),
 /*12*/ VA(TL_W_LINK_H2D, "cxl_h2d",         "cross",  0,                                   13, SRC_D11),
 /*13*/ VA(TL_W_DEV,     "dev_push",         "push",   0,                                   14, SRC_D11),
 /*14*/ VA(TL_W_LINK_D2H, "cxl_d2h",         "cross",  0,                                   4, SRC_D11),
 /*15*/ VA(TL_W_REQ_CHA, "response_service", "comp",   A_TOR_FREE_REQ,                      16, SRC_D11),
 /*16*/ VA(TL_W_LINK_H2D, "cxl_h2d",         "cross",  A_DEV_COMPLETE,                      17, SRC_D11),
 /*17*/ VA(TL_W_UPI_LS2RS, "upi_ls2rs",      "cross",  0,                                   18, SRC_RSF),
 /*18*/ VA(TL_W_HOME_CHA, "rsf_service",     "remove", A_RSF_REMOVE,                        -1, SRC_RSF),
};

/* SF victim recall -- host-initiated back-invalidation.  The victim way was
 * already picked in tl_sf_alloc; this chain only counts the lookup that found
 * it.  The device answers RspI, or RspIFwdM with data when its copy is dirty;
 * the LLC deposit action is skipped by the engine on a clean response
 * (recall_dirty_dst=llc). */
static const tl_node_t N_sf_recall_near[] = {
 /*0*/ VA(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         1, SRC_D11),
 /*1*/ VA(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   2, SRC_D11),
 /*2*/ VA(TL_W_DEV,      "dev_lookup",       "lookup", A_DEV_INVALIDATE,                    3, SRC_D11),
 /*3*/ VA(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   4, SRC_D11),
 /*4*/ VA(TL_W_LS_CHA,   "host_ingress",     "ipq",    A_TOR_ALLOC_IPQ,                     5, SRC_D11),
 /*5*/ VA(TL_W_LS_CHA,   "sf_service",       "remove", A_SF_REMOVE,                         6, SRC_D11),
 /*6*/ VA(TL_W_LS_CHA,   "llc_service",      "deposit", A_LLC_LOOKUP | A_LLC_DEPOSIT,       7, SRC_D11),
 /*7*/ VA(TL_W_LS_CHA,   "response_service", "comp",   A_TOR_FREE_IPQ | A_DEV_COMPLETE,     -1, SRC_D11),
};
static const tl_node_t N_sf_recall_far[] = {
 /*0*/ VA(TL_W_LS_CHA,   "sf_service",       "lookup", A_SF_LOOKUP,                         1, SRC_D11),
 /*1*/ VA(TL_W_LINK_H2D, "cxl_h2d",          "cross",  0,                                   2, SRC_D11),
 /*2*/ VA(TL_W_DEV,      "dev_lookup",       "lookup", A_DEV_INVALIDATE,                    3, SRC_D11),
 /*3*/ VA(TL_W_LINK_D2H, "cxl_d2h",          "cross",  0,                                   4, SRC_D11),
 /*4*/ VA(TL_W_LS_CHA,   "host_ingress",     "ipq",    A_TOR_ALLOC_IPQ,                     5, SRC_D11),
 /*5*/ VA(TL_W_LS_CHA,   "sf_service",       "remove", A_SF_REMOVE,                         6, SRC_D11),
 /*6*/ VA(TL_W_LS_CHA,   "llc_service",      "deposit", A_LLC_LOOKUP | A_LLC_DEPOSIT,       7, SRC_D11),
 /*7*/ VA(TL_W_LS_CHA,   "response_service", "comp",   A_TOR_FREE_IPQ | A_DEV_COMPLETE,     8, SRC_D11),
 /*8*/ VA(TL_W_UPI_LS2RS, "upi_ls2rs",       "cross",  0,                                   9, SRC_RSF),
 /*9*/ VA(TL_W_HOME_CHA, "rsf_service",      "remove", A_RSF_REMOVE,                        -1, SRC_RSF),
};

/* A dirty host LLC victim, evicted to make room for a deposit.  No TOR: the
 * writeback takes the CHA's internal WB path.  ** Author review item. ** */
static const tl_node_t N_llc_wb_near[] = {
 /*0*/ VA(TL_W_HOME_CHA, "dir_service",      "update", A_DIR_UPDATE,                        1, SRC_D11),
 /*1*/ VA(TL_W_HOME_IMC, "imc_write",        "write",  A_IMC_WRITE | A_DEV_COMPLETE,        -1, SRC_D11),
};
static const tl_node_t N_llc_wb_far[] = {
 /*0*/ VA(TL_W_UPI_LS2RS, "upi_ls2rs",       "cross",  0,                                   1, SRC_D11),
 /*1*/ VA(TL_W_HOME_CHA, "host_ingress",     "rrq",    A_TOR_ALLOC_HOME,                    2, SRC_D11),
 /*2*/ VA(TL_W_HOME_CHA, "dir_service",      "update", A_DIR_UPDATE,                        3, SRC_D11),
 /*3*/ VA(TL_W_HOME_IMC, "imc_write",        "write",  A_IMC_WRITE | A_TOR_FREE_HOME | A_DEV_COMPLETE, -1, SRC_D11),
};

/* ======================================================================== */
/*  The table.  Order matters only for readability: the (opcode, full_line,  */
/*  home, llc_hit) keys are disjoint, and -1 means "any".                    */
/* ======================================================================== */

#define NN(a) (a), (int)(sizeof (a) / sizeof (a)[0])
#define SRC_P2 "doc/writing/plots/breakdown/hypothesis_segments.csv bar=%s path=2"
#define CMP_RD   "data and permission are at the device (dev_install completes)"
#define CMP_RDNC "the data has landed at the device; nothing is installed"
#define CMP_PERM "write permission is at the device; no data returns"
#define CMP_NCW  "the device-visible ExtCmp for the NC write"
#define CMP_PUSH "the pushed line has been handed to the host LLC"
#define CMP_EVT  "the host has acknowledged the eviction"
#define CMP_RCL  "the SF way is free and the device tag is gone"
#define CMP_WB   "the dirty LLC victim has reached memory"

static const tl_flow_t FLOWS[] = {
 { "rdcurr_near",            TL_OPC_RDCURR,      -1, TL_SOCK_LS, 0, NN(N_rdcurr_near),        CMP_RDNC, "bar InterD RdCurr, path 2" },
 { "rdcurr_near_llchit",     TL_OPC_RDCURR,      -1, TL_SOCK_LS, 1, NN(N_rdcurr_near_llchit), CMP_RDNC, "bar InterD RdCurr, path 2, D9 LLC-hit variant" },
 { "rdcurr_far",             TL_OPC_RDCURR,      -1, TL_SOCK_RS, 0, NN(N_rdcurr_far),         CMP_RDNC, "bar InterC/D RdCurr, path 4" },
 { "rdcurr_far_llchit",      TL_OPC_RDCURR,      -1, TL_SOCK_RS, 1, NN(N_rdcurr_far_llchit),  CMP_RDNC, "bar InterC/D RdCurr, path 4, D9 LLC-hit variant" },
 { "rdshared_near",          TL_OPC_RDSHARED,    -1, TL_SOCK_LS, 0, NN(N_rd_near),            CMP_RD,   "bar InterD RdShared, path 2" },
 { "rdshared_near_llchit",   TL_OPC_RDSHARED,    -1, TL_SOCK_LS, 1, NN(N_rd_near_llchit),     CMP_RD,   "bar InterD RdShared, path 2, D9 LLC-hit variant" },
 { "rdshared_far",           TL_OPC_RDSHARED,    -1, TL_SOCK_RS, 0, NN(N_rd_far),             CMP_RD,   "bar InterC/D RdShared, path 4" },
 { "rdshared_far_llchit",    TL_OPC_RDSHARED,    -1, TL_SOCK_RS, 1, NN(N_rd_far_llchit),      CMP_RD,   "bar InterC/D RdShared, path 4, D9 LLC-hit variant" },
 { "rdown_near",             TL_OPC_RDOWN,       -1, TL_SOCK_LS, 0, NN(N_rd_near),            CMP_RD,   "bar InterD RdOwn, path 2 (same chain as RdShared; the SF entry is E/M-like)" },
 { "rdown_near_llchit",      TL_OPC_RDOWN,       -1, TL_SOCK_LS, 1, NN(N_rd_near_llchit),     CMP_RD,   "bar InterD RdOwn, path 2, D9 LLC-hit variant" },
 { "rdown_far",              TL_OPC_RDOWN,       -1, TL_SOCK_RS, 0, NN(N_rd_far),             CMP_RD,   "bar InterC/D RdOwn, path 4" },
 { "rdown_far_llchit",       TL_OPC_RDOWN,       -1, TL_SOCK_RS, 1, NN(N_rd_far_llchit),      CMP_RD,   "bar InterC/D RdOwn, path 4, D9 LLC-hit variant" },
 { "rdownnodata_near",       TL_OPC_RDOWNNODATA, -1, TL_SOCK_LS, 0, NN(N_rdnodata_near),      CMP_PERM, "tl_smoke A4 (2026-09-08): no directory read, no memory read, OSB snoop -- the wowrinvf_near chain without the write" },
 { "rdownnodata_near_llchit",TL_OPC_RDOWNNODATA, -1, TL_SOCK_LS, 1, NN(N_rdnodata_near_llchit), CMP_PERM, "assumed; D9 LLC-hit variant" },
 { "rdownnodata_far",        TL_OPC_RDOWNNODATA, -1, TL_SOCK_RS, 0, NN(N_rdnodata_far),       CMP_PERM, "assumed, from bar InterC/D RdOwn path 4" },
 { "rdownnodata_far_llchit", TL_OPC_RDOWNNODATA, -1, TL_SOCK_RS, 1, NN(N_rdnodata_far_llchit), CMP_PERM, "assumed; D9 LLC-hit variant" },
 { "wowrinvf_near",          TL_OPC_WOWRINVF,    -1, TL_SOCK_LS, -1, NN(N_wowrinvf_near),     CMP_NCW,  "bar InterD WOWrInvF, path 2" },
 { "wowrinvf_far",           TL_OPC_WOWRINVF,    -1, TL_SOCK_RS, -1, NN(N_wowrinvf_far),      CMP_NCW,  "bar InterC/D WOWrInvF, path 4" },
 { "wowrinv_near",           TL_OPC_WOWRINV,     -1, TL_SOCK_LS, -1, NN(N_wowrinv_near),      CMP_NCW,  "bar InterD WOWrInvF path 2 + the D10 RMW read" },
 { "wowrinv_far",            TL_OPC_WOWRINV,     -1, TL_SOCK_RS, -1, NN(N_wowrinv_far),       CMP_NCW,  "bar InterC/D WOWrInvF path 4 + the D10 RMW read" },
 { "itomwr_near",            TL_OPC_ITOMWR,      -1, TL_SOCK_LS, -1, NN(N_itomwr_near),       CMP_PUSH, "bar InterD ItoMWr, path 2" },
 { "itomwr_far",             TL_OPC_ITOMWR,      -1, TL_SOCK_RS, -1, NN(N_itomwr_far),        CMP_PUSH, "bar InterC/D ItoMWr, path 4" },
 { "cleanevictnodata_near",  TL_OPC_CLEANEVICTNODATA, -1, TL_SOCK_LS, -1, NN(N_cleanevictnodata_near), CMP_EVT, "D11; device_evict_destination.md s1 (an S victim leaves no host copy)" },
 { "cleanevictnodata_far",   TL_OPC_CLEANEVICTNODATA, -1, TL_SOCK_RS, -1, NN(N_cleanevictnodata_far),  CMP_EVT, "D11 + the posted RSF removal at the far home" },
 { "cleanevict_near",        TL_OPC_CLEANEVICT,  -1, TL_SOCK_LS, -1, NN(N_evict_data_near),   CMP_EVT,  "D11; device_evict_destination.md s1 (an E victim lands in the LS LLC)" },
 { "cleanevict_far",         TL_OPC_CLEANEVICT,  -1, TL_SOCK_RS, -1, NN(N_cleanevict_far),    CMP_EVT,  "D11; that doc s5 (a clean far victim still lands in a host LLC)" },
 { "dirtyevict_near",        TL_OPC_DIRTYEVICT,  -1, TL_SOCK_LS, -1, NN(N_evict_data_near),   CMP_EVT,  "D11; device_evict_destination.md s1 (an M victim lands in the LS LLC, in M)" },
 { "dirtyevict_far",         TL_OPC_DIRTYEVICT,  -1, TL_SOCK_RS, -1, NN(N_dirtyevict_far),    CMP_EVT,  "D11; that doc s5 (a dirty far victim goes to DRAM)" },
 { "sf_recall_near",         TL_OPC_SF_RECALL,   -1, TL_SOCK_LS, -1, NN(N_sf_recall_near),    CMP_RCL,  "D11; ds s3.2.1 (the way is reusable only after the ack)" },
 { "sf_recall_far",          TL_OPC_SF_RECALL,   -1, TL_SOCK_RS, -1, NN(N_sf_recall_far),     CMP_RCL,  "D11 + the posted RSF removal at the far home" },
 { "llc_wb_near",            TL_OPC_LLC_WB,      -1, TL_SOCK_LS, -1, NN(N_llc_wb_near),       CMP_WB,   "D11; assumed: an LLC victim writeback books no TOR entry" },
 { "llc_wb_far",             TL_OPC_LLC_WB,      -1, TL_SOCK_RS, -1, NN(N_llc_wb_far),        CMP_WB,   "D11; the far home's RRQ tracker covers the writeback" },
};
#define N_FLOWS ((int)(sizeof FLOWS / sizeof FLOWS[0]))

int tl_flows_count(void) { return N_FLOWS; }
const tl_flow_t *tl_flow_at(int i) { return (i >= 0 && i < N_FLOWS) ? &FLOWS[i] : NULL; }

static int key_ok(int8_t want, int have) { return want < 0 || want == have; }

const tl_flow_t *tl_flow_match(tl_opcode_t opc, int full_line, tl_sock_t home, int llc_hit)
{
    for (int i = 0; i < N_FLOWS; i++) {
        const tl_flow_t *f = &FLOWS[i];
        if (f->opcode != opc) continue;
        if (!key_ok(f->full_line, full_line)) continue;
        if (!key_ok(f->home, (int)home)) continue;
        if (!key_ok(f->llc_hit, llc_hit)) continue;
        return f;
    }
    return NULL;
}

/* ======================================================================== */
/*  Validation and the flows.json emit.                                      */
/* ======================================================================== */

/* Walk every branch of @f from node 0, counting in-edges and checking that
 * every index is in range, every branch terminates and no cycle exists. */
static int walk(const tl_flow_t *f, int8_t *in_edge, int8_t *onstack, int node, int depth)
{
    while (node >= 0) {
        if (node >= f->n_nodes) {
            fprintf(stderr, "tl_flows: %s: node index %d out of range\n", f->flow_id, node);
            return -1;
        }
        if (depth > 4 * f->n_nodes) {
            fprintf(stderr, "tl_flows: %s: cycle or runaway chain at node %d\n", f->flow_id, node);
            return -1;
        }
        const tl_node_t *n = &f->nodes[node];
        if (n->kind == TL_N_JOIN) {
            /* a JOIN is entered twice by construction; only the second arrival
             * continues, so walk past it once. */
            if (onstack[node]++) return 0;
        } else if (onstack[node]++) {
            fprintf(stderr, "tl_flows: %s: node %d reached twice on a non-join path\n", f->flow_id, node);
            return -1;
        }
        if (n->kind == TL_N_VISIT && (!n->module_id || !n->operation)) {
            fprintf(stderr, "tl_flows: %s: node %d is a VISIT with no module/operation\n", f->flow_id, node);
            return -1;
        }
        if (n->kind == TL_N_FORK) {
            if (n->fork_to < 0 || n->fork_to >= f->n_nodes) {
                fprintf(stderr, "tl_flows: %s: node %d forks to %d, out of range\n", f->flow_id, node, n->fork_to);
                return -1;
            }
            in_edge[n->fork_to]++;
            if (walk(f, in_edge, onstack, n->fork_to, depth + 1)) return -1;
        }
        if (n->next >= 0) {
            if (n->next >= f->n_nodes) {
                fprintf(stderr, "tl_flows: %s: node %d -> %d, out of range\n", f->flow_id, node, n->next);
                return -1;
            }
            in_edge[n->next]++;
        }
        node = n->next;
        depth++;
    }
    return 0;
}

static int count_bit(const tl_flow_t *f, uint32_t bit)
{
    int n = 0;
    for (int i = 0; i < f->n_nodes; i++) n += !!(f->nodes[i].actions & bit);
    return n;
}

int tl_flows_validate(void)
{
    int bad = 0;
    for (int i = 0; i < N_FLOWS; i++) {
        const tl_flow_t *f = &FLOWS[i];
        int8_t in_edge[128] = { 0 }, onstack[128] = { 0 };
        if (f->n_nodes <= 0 || f->n_nodes > 128) {
            fprintf(stderr, "tl_flows: %s: %d nodes\n", f->flow_id, f->n_nodes);
            bad++; continue;
        }
        if (walk(f, in_edge, onstack, 0, 0)) { bad++; continue; }
        for (int k = 0; k < f->n_nodes; k++) {
            const tl_node_t *n = &f->nodes[k];
            if (!onstack[k]) {
                fprintf(stderr, "tl_flows: %s: node %d is unreachable\n", f->flow_id, k);
                bad++;
            }
            if (n->kind == TL_N_JOIN) {
                if (n->join_id < 0 || n->join_id >= 8) {
                    fprintf(stderr, "tl_flows: %s: node %d join_id %d out of [0,8)\n", f->flow_id, k, n->join_id);
                    bad++;
                }
                if (in_edge[k] != 2) {
                    fprintf(stderr, "tl_flows: %s: JOIN node %d has %d arrivals, want exactly 2\n",
                            f->flow_id, k, in_edge[k]);
                    bad++;
                }
                if (n->next < 0) {
                    fprintf(stderr, "tl_flows: %s: JOIN node %d has no continuation\n", f->flow_id, k);
                    bad++;
                }
            } else if (in_edge[k] > 1) {
                fprintf(stderr, "tl_flows: %s: node %d has %d arrivals but is not a JOIN\n",
                        f->flow_id, k, in_edge[k]);
                bad++;
            }
        }
        /* two JOIN nodes must not share an id inside one flow: the engine keys
         * arrival bookkeeping on the id. */
        for (int a = 0; a < f->n_nodes; a++)
            for (int b = a + 1; b < f->n_nodes; b++)
                if (f->nodes[a].kind == TL_N_JOIN && f->nodes[b].kind == TL_N_JOIN &&
                    f->nodes[a].join_id == f->nodes[b].join_id) {
                    fprintf(stderr, "tl_flows: %s: nodes %d and %d share join_id %d\n",
                            f->flow_id, a, b, f->nodes[a].join_id);
                    bad++;
                }
        static const struct { uint32_t a, fr; const char *name; } PAIR[] = {
            { A_TOR_ALLOC_REQ,  A_TOR_FREE_REQ,  "req" },
            { A_TOR_ALLOC_HOME, A_TOR_FREE_HOME, "home" },
            { A_TOR_ALLOC_IPQ,  A_TOR_FREE_IPQ,  "ipq" },
        };
        for (size_t k = 0; k < sizeof PAIR / sizeof PAIR[0]; k++) {
            int na = count_bit(f, PAIR[k].a), nf = count_bit(f, PAIR[k].fr);
            if (na != nf || na > 1) {
                fprintf(stderr, "tl_flows: %s: TOR %s alloc=%d free=%d (want 0 or 1 of each)\n",
                        f->flow_id, PAIR[k].name, na, nf);
                bad++;
            }
        }
        uint32_t all = 0;
        for (int k = 0; k < f->n_nodes; k++) all |= f->nodes[k].actions;
        if (!(all & (A_DATA_READY | A_PERM_READY | A_DEV_COMPLETE))) {
            fprintf(stderr, "tl_flows: %s: no completion action\n", f->flow_id);
            bad++;
        }
        if (!f->completion || !f->sources) {
            fprintf(stderr, "tl_flows: %s: missing completion/sources text\n", f->flow_id);
            bad++;
        }
    }
    return bad ? -1 : 0;
}

static void js(FILE *o, const char *s)
{
    fputc('"', o);
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { fputc('\\', o); fputc(c, o); }
        else if (c < 0x20) fprintf(o, "\\u%04x", c);
        else fputc(c, o);
    }
    fputc('"', o);
}

static const char *kind_name(uint8_t k)
{
    switch (k) {
    case TL_N_VISIT: return "visit";
    case TL_N_FORK:  return "fork";
    case TL_N_JOIN:  return "join";
    default:         return "end";
    }
}

int tl_flows_emit_json(FILE *out)
{
    if (!out) return -1;
    fprintf(out, "{\n \"schema_version\": 1,\n \"flows\": [\n");
    for (int i = 0; i < N_FLOWS; i++) {
        const tl_flow_t *f = &FLOWS[i];
        fprintf(out, "  {\n   \"flow_id\": ");
        js(out, f->flow_id);
        fprintf(out, ",\n   \"match\": {\"opcode\": ");
        js(out, tl_opcode_name[f->opcode]);
        fprintf(out, ", \"full_line\": %d, \"home\": ", f->full_line);
        if (f->home < 0) fputs("null", out); else js(out, tl_sock_name[f->home]);
        fprintf(out, ", \"llc_hit\": %d},\n   \"nodes\": [\n", f->llc_hit);
        for (int k = 0; k < f->n_nodes; k++) {
            const tl_node_t *n = &f->nodes[k];
            fprintf(out, "    {\"i\": %d, \"kind\": ", k);
            js(out, kind_name(n->kind));
            if (n->kind == TL_N_VISIT) {
                fputs(", \"where\": ", out); js(out, tl_where_name[n->where]);
                fputs(", \"module\": ", out); js(out, n->module_id);
                fputs(", \"operation\": ", out); js(out, n->operation);
            }
            if (n->kind == TL_N_JOIN) fprintf(out, ", \"join_id\": %d", n->join_id);
            fputs(", \"actions\": [", out);
            int first = 1;
            for (int b = 0; b < TL_ACTION_N; b++)
                if (n->actions & (1u << b)) {
                    if (!first) fputs(", ", out);
                    js(out, tl_action_name[b]); first = 0;
                }
            fputs("]", out);
            if (n->evidence) { fputs(", \"evidence\": ", out); js(out, n->evidence); }
            if (n->source)   { fputs(", \"source\": ", out);   js(out, n->source); }
            fprintf(out, "}%s\n", k + 1 < f->n_nodes ? "," : "");
        }
        fputs("   ],\n   \"edges\": [", out);
        {
            int first = 1;
            for (int k = 0; k < f->n_nodes; k++) {
                const tl_node_t *n = &f->nodes[k];
                if (n->next >= 0) { fprintf(out, "%s[%d, %d]", first ? "" : ", ", k, n->next); first = 0; }
                if (n->kind == TL_N_FORK && n->fork_to >= 0) {
                    fprintf(out, "%s[%d, %d]", first ? "" : ", ", k, n->fork_to); first = 0;
                }
            }
        }
        fputs("],\n   \"completion_conditions\": ", out); js(out, f->completion);
        fputs(",\n   \"sources\": ", out); js(out, f->sources);
        fprintf(out, "\n  }%s\n", i + 1 < N_FLOWS ? "," : "");
    }
    fputs(" ]\n}\n", out);
    return ferror(out) ? -1 : 0;
}
