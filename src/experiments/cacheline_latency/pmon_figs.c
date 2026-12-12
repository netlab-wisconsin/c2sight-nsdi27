/*
 * pmon_figs.c — cacheline_state_latency: the counter machinery.
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * OWNS: the 18-pass CHA event table and its umask encodings, the M2M PCICFG
 * boxes, the iMC CAS perf counters, the WORK-IDLE replay windows (single-line
 * and CHA-bucket), the PA->CHA hammer that localises the home CHA, the bucket
 * builder, and pmon_phase -- which accumulates every figure the report prints.
 *
 * The umask comments are load-bearing. Several encodings here contradict the
 * uncore manual and were settled by probe (SNOOP_RESP 0x20 fires on 2S; the
 * TOR loc/rem field names are inverted; M2M unit-ctl bit 0 freezes). Do not
 * "correct" one against a table without re-running its calibration.
 *
 * DOES NOT OWN: the printing. Every figure lands in the g_* accumulators
 * declared in csl_internal.h and report.c formats them. It also does not own
 * the ops it replays -- seed_line / measure_line / build_host_shared come from
 * host_arm.c and dev_seed_line / dev_measure_line from device_arm.c, so the
 * counted window is the same code the timed phase measured.
 *
 * NOTE (deliberate): this file keeps its own CHA-PMON programming rather than
 * using plat_pmon_cha. That migration needs hardware to confirm.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <immintrin.h>
#include <numa.h>
#include <numaif.h>
#include <sys/mman.h>
#include <dirent.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>

#include "platform/plat_ops.h"
#include "platform/plat_timer.h"
#include "freqpin.h"
#include "platform/plat_msr.h"
#include "util.h"
#include "device/traffic_generator.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "device/clst_mon.h"
#include "device/avmm.h"
#include "device/clst_monitor_host.h"   /* clst_global_read_timer + CLST_OFF_GLOBAL_TIMER (host-window stamp) */

#include "coherence/cha_sieve.h"   /* the ONE hammer loop + argmax/clarity gate */
#include "coherence/line_state.h"
#include "csl_internal.h"

/* local umasks (mirror hdm_xsocket_snoop.c) */
#define UM_SNOOP_RESP_LAND  0x3C   /* RSPIFWD|RSPSFWD|RSPWB|RSPFWDWB -> snoop landed on remote
                                    * owner. RSPFWDWB (0x20) is REQUIRED: SPR answers a
                                    * SnpData-hits-M with Rsp*Fwd*WB (fwd to requester + WB to
                                    * home) even on 2S, despite the manual's "4s only" note; the
                                    * documented Rsp*WB (0x10) path never fires. Probed 2026-07-24
                                    * (bin/snoop_resp_bin_probe: M arm fwdwb=0.99, wb=0.00; E arm
                                    * sfwd=0.98). Runs before this date undercounted M-holder
                                    * corners (read ~0.2 there). */
#define UM_DIR_UPDATE_ANY   0x03
#define UM_OSB_BCST         0x1F
#define UM_HITME_HIT_ANY    0x1F
#define UM_HITME_MISS_RDINV 0x80   /* HitMe miss on a read/inval req (matches sr_probe/hitme_dir_probe.c) */

/* DIR_UPDATE (0x54) pipe split: HA = home-agent service path; TOR = directory
 * write triggered by a remote request hitting this SF/LLC and forwarding C2C.
 * UM_DIR_UPDATE_ANY (0x03) above = HA|TOR (the combined PASS_C figure). */
#define UM_DIR_UPDATE_HA      0x01
#define UM_DIR_UPDATE_TOR     0x02
/* HITME_UPDATE (0x61): writes to the on-die directory cache (HitMe). SHARED =
 * upgrade entry to S; RDINVOWN = upgrade on a RdInvOwn (toward owned/M). This is
 * the *cache* layer above the DRAM directory -- distinct from DIR_UPDATE. */
#define UM_HITME_UPD_SHARED   0x04
#define UM_HITME_UPD_RDINVOWN 0x08

/* TOR_INSERTS (0x35) presets: the manual (Table 2-124) 'xtra[57:32]' value is
 * placed at ctl bits [57:32], i.e. ext = xtra<<32 (same convention as the
 * LLC_LOOKUP ext filter); umask[15:8]=0x01 selects the iA-core source. */
#define TOR_EXT(xtra)         (((uint64_t)(xtra)) << 32)
#define UM_TOR_IA             0x01
#define TOR_XTRA_IA_HIT       0xC001FDULL   /* iA requests that hit the LLC      */
#define TOR_XTRA_IA_MISS      0xC001FEULL   /* iA requests that missed (any opc) */
#define TOR_XTRA_IA_MISS_DRD  0xC817FEULL   /* iA miss, demand data read (load)  */
#define TOR_XTRA_IA_MISS_RFO  0xC807FEULL   /* iA miss, RFO (store ownership)    */

/* IMC_READS_COUNT (0x59) / IMC_WRITES_COUNT (0x5B): reads/writes THIS CHA issued
 * to its local memory controller (iMC) -- the most direct "did this line touch
 * local DRAM" signal. No per-PA filter exists, but the HOME CHA localizes it to
 * the line's hash slice. umask ORs the priority classes; "all" counts every
 * access regardless of NORMAL vs ISOCH priority (manual Tables 2-87/2-88). */
#define UM_IMC_RD_ALL   0x03   /* NORMAL | PRIORITY                                  */
#define UM_IMC_WR_ALL   0x0F   /* FULL | PARTIAL | FULL_PRIORITY | PARTIAL_PRIORITY  */

/* LLC_LOOKUP (0x34) cache-state probe. State lives in umask[15:8] and MUST be
 * paired with a request filter in the extended umask ext[57:32] or the event
 * counts nothing (manual ref 639667 Table 2-74). State bits (authoritative,
 * note S/E/M/F bit order is low->high, NOT the descending order an earlier
 * probe assumed):
 *   LLC:  I=0x01  S=0x10  E=0x20  M=0x40  F=0x80
 *   SF :  SF_S=0x02  SF_E=0x04  SF_H(HitMe)=0x08
 * The ext filter 0x1FE0<<32 is the manual's MISS_ALL request mask = any request,
 * all sources, both homes -- so the count reflects the line's resident state
 * regardless of op (R/W/device). Request AND State AND HOM are ANDed. */
/* Since 2026-09-11 these spell the L0 macros (plat_msr.h, Tables 2-74 and
 * 2-89) instead of repeating their values; the values did not move
 * (llc_breakdown_counters ds s5.1, and `make check` is the proof). */
#define LLC_ST_S   UM_LLC_LOOKUP_S
#define LLC_ST_E   UM_LLC_LOOKUP_E
#define LLC_ST_M   UM_LLC_LOOKUP_M
#define LLC_ST_F   UM_LLC_LOOKUP_F
#define SF_ST_S    UM_LLC_LOOKUP_SF_S
#define SF_ST_E    UM_LLC_LOOKUP_SF_E
#define SF_ST_H    UM_LLC_LOOKUP_SF_H
#define LLC_REQ_ANY_EXT  (LLC_XTRA_ANY_ALL << LLC_XTRA_SHIFT)   /* any req / all sources / both homes */


const pass_t g_passes[NPASS] = {
    [PASS_A] = { "snoops_sent", {
        { "snoops_sent_bcst_local",    CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_BCST_LOCAL_MASK    },
        { "snoops_sent_bcst_remote",   CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_BCST_REMOTE_MASK   },
        { "snoops_sent_direct_local",  CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_DIRECT_LOCAL_MASK  },
        { "snoops_sent_direct_remote", CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_DIRECT_REMOTE_MASK },
    }, 4 },
    [PASS_B] = { "directory", {
        { "dir_lookup_snp",   CHA_EV_DIR_LOOKUP,  0x01 },
        { "dir_lookup_nosnp", CHA_EV_DIR_LOOKUP,  0x02 },
        { "osb_bcst",         CHA_EV_OSB,         UM_OSB_BCST },
        { "snoops_sent_all",  CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK },
    }, 4 },
    [PASS_C] = { "hitme_resp", {
        { "hitme_miss",     CHA_EV_HITME_MISS,   UM_HITME_MISS_RDINV },
        { "hitme_hit",      CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY    },
        { "snoop_resp_lnd", CHA_EV_SNOOP_RESP,   UM_SNOOP_RESP_LAND  },
        { "dir_update",     CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_ANY   },
    }, 4 },
    [PASS_D] = { "requests", {
        { "req_rd_local",  CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_READS_LOCAL   },
        { "req_rd_remote", CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_READS_REMOTE  },
        { "req_wr_local",  CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_WRITES_LOCAL  },
        { "req_wr_remote", CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_WRITES_REMOTE },
    }, 4 },
    [PASS_E] = { "llc_state", {
        { "llc_s", CHA_EV_LLC_LOOKUP, LLC_ST_S, LLC_REQ_ANY_EXT },
        { "llc_m", CHA_EV_LLC_LOOKUP, LLC_ST_M, LLC_REQ_ANY_EXT },
        { "llc_e", CHA_EV_LLC_LOOKUP, LLC_ST_E, LLC_REQ_ANY_EXT },
        { "llc_f", CHA_EV_LLC_LOOKUP, LLC_ST_F, LLC_REQ_ANY_EXT },
    }, 4 },
    [PASS_F] = { "sf_state", {
        { "sf_s", CHA_EV_LLC_LOOKUP, SF_ST_S, LLC_REQ_ANY_EXT },
        { "sf_e", CHA_EV_LLC_LOOKUP, SF_ST_E, LLC_REQ_ANY_EXT },
        { "sf_h", CHA_EV_LLC_LOOKUP, SF_ST_H, LLC_REQ_ANY_EXT },
        { "hitme_lookup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY },
    }, 4 },
    [PASS_G] = { "dir_hitme", {
        { "dir_update_ha",      CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_HA      },
        { "dir_update_tor",     CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_TOR     },
        { "hitme_upd_shared",   CHA_EV_HITME_UPDATE, UM_HITME_UPD_SHARED   },
        { "hitme_upd_rdinvown", CHA_EV_HITME_UPDATE, UM_HITME_UPD_RDINVOWN },
    }, 4 },
    [PASS_H] = { "tor_insert", {
        { "tor_ia_hit",      CHA_EV_TOR_INSERTS, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA_HIT)      },
        { "tor_ia_miss",     CHA_EV_TOR_INSERTS, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA_MISS)     },
        { "tor_ia_miss_drd", CHA_EV_TOR_INSERTS, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA_MISS_DRD) },
        { "tor_ia_miss_rfo", CHA_EV_TOR_INSERTS, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA_MISS_RFO) },
    }, 4 },
    /* TOR_INSERTS by SOURCE QUEUE (umask[15:8]). PASS_H above is the iA-core
     * source (0x01). A CXL device's coherent D2H request lands at the HOME CHA
     * under a NON-iA queue and is otherwise invisible -- we don't know a priori
     * which, so probe the candidates + the all-source total. ext=NOFILT (any
     * opcode, hit+miss). Source umasks are pmon_msr.h's validated constants.
     * Used by doc/closed_issues/rd_curr_host_handling.md (device RdCurr study). */
    [PASS_I] = { "tor_src", {
        { "tor_io",  CHA_EV_TOR_INSERTS, TOR_UMASK_IO,  TOR_EXT(TOR_XTRA_NOFILT) }, /* IIO/IOSF (CXL device path) */
        { "tor_rrq", CHA_EV_TOR_INSERTS, TOR_UMASK_RRQ, TOR_EXT(TOR_XTRA_NOFILT) }, /* remote-socket reads (UPI)  */
        { "tor_ipq", CHA_EV_TOR_INSERTS, TOR_UMASK_IPQ, TOR_EXT(TOR_XTRA_NOFILT) }, /* remote-socket snoops       */
        { "tor_all", CHA_EV_TOR_INSERTS, TOR_UMASK_ALL, TOR_EXT(TOR_XTRA_NOFILT) }, /* every source (total)       */
    }, 4 },
    /* TOR residency (latency_breakdown P3): OCCUPANCY/INSERTS x uncore-period =
     * Intel AVG_DEMAND_RD_MISS_*_LATENCY. TOR_OCCUPANCY (0x36) is counter-0-only,
     * so it MUST be slot 0 (same layout as src/lat_breakdown/tor_residency_probe.c).
     * PASS_J = requester / local-home iA demand-read miss; PASS_K = remote-home
     * RRQ (request arriving over UPI), RdData (0x502) opcode-matched. Pair OCC/INS
     * from the same pass: R_ns = occ/ins x (1/uncore_GHz). Used to localise t_devX
     * (s_r_insights.md): is the +40 ns home-side (R_home grows) or front-end? */
    [PASS_J] = { "tor_occ_ia", {
        { "tor_occ_drd", CHA_EV_TOR_OCCUPANCY, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA_MISS_DRD) }, /* ctr0: occupancy */
        { "tor_ins_drd", CHA_EV_TOR_INSERTS,   UM_TOR_IA, TOR_EXT(TOR_XTRA_IA_MISS_DRD) },
        { "tor_clk_ia",  CHA_EV_CLOCKTICKS,    0,         0                             },
    }, 3 },
    [PASS_K] = { "tor_occ_rrq", {
        { "tor_occ_rrq", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ, TOR_EXT(TOR_XTRA_RRQ_RDDATA) }, /* ctr0: occupancy */
        { "tor_ins_rrq", CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ, TOR_EXT(TOR_XTRA_RRQ_RDDATA) },
        { "tor_clk_rrq", CHA_EV_CLOCKTICKS,    0,             0                            },
    }, 3 },
    /* CHA -> local iMC traffic: did the measured op actually reach local DRAM?
     * IMC_READS_COUNT/IMC_WRITES_COUNT count reads/writes THIS CHA issued to the
     * memory controller; on the HOME CHA this is the line's local-DRAM access
     * count. NOT a request-origin proxy like REQUESTS (PASS_D) -- a request that
     * hits cache/directory never gets here. Reg-restriction 0-3 -> any slot. */
    [PASS_L] = { "cha_imc", {
        { "imc_reads",  CHA_EV_IMC_READS_COUNT,  UM_IMC_RD_ALL },
        { "imc_writes", CHA_EV_IMC_WRITES_COUNT, UM_IMC_WR_ALL },
    }, 2 },
    /* Demand-read (DRd) miss split by HOME locality: local-socket DRAM vs remote
     * (UPI) DRAM. iA-core source only (a CXL-device read lands under IIO/IPQ; see
     * PASS_I). LANDMINE: the loc/rem filter bits are INVERTED vs their names --
     * use the validated TOR_XTRA_IA_MISS_DRD_{LOCAL,REMOTE} constants verbatim,
     * never hand-build loc/rem (see pmon_msr.h). local + remote should ~= any. */
    [PASS_M] = { "tor_drd_loc", {
        { "tor_drd_miss_local",  CHA_EV_TOR_INSERTS, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA_MISS_DRD_LOCAL)  },
        { "tor_drd_miss_remote", CHA_EV_TOR_INSERTS, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA_MISS_DRD_REMOTE) },
        { "tor_drd_miss_any",    CHA_EV_TOR_INSERTS, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA_MISS_DRD)         },
    }, 3 },
    /* Device TOR residency (wowrinvf_breakdown, 2026-09-03): TOR_OCCUPANCY /
     * TOR_INSERTS on the PRQ_NON_IOSF class = the CXL.cache D2H request's own
     * TOR lifetime at the home CHA. Encoding = bw_pmon.h BW_PMON_PRQ_OCC (umask
     * 0x20 + xtra NOFILT), measured alive 2026-08-21 (58 ns at the RdCurr
     * ceiling). Occupancy is ctr0-only -> slot 0. R_ns = occ/ins / f_uncore;
     * pin MSR 0x620 for the run or the cycles->ns conversion is undefined. */
    [PASS_N] = { "tor_occ_prq", {
        { "tor_occ_prq", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_PRQ_NON_IOSF, TOR_EXT(TOR_XTRA_NOFILT) }, /* ctr0 */
        { "tor_ins_prq", CHA_EV_TOR_INSERTS,   TOR_UMASK_PRQ_NON_IOSF, TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_clk_prq", CHA_EV_CLOCKTICKS,    0,                      0                        },
    }, 3 },
    /* PRQ ingress rejects: does the home CHA bounce a device write before it
     * gets a TOR entry? RxC_PRQ0_REJECT = set 0 (credit reasons, all umask
     * bits); RxC_PRQ1_REJECT = set 1 (HA / LLC or SF victim / way conflict /
     * allow-snoop / PA match), 0xFE so the ANY0 alias of set 0 is not counted
     * twice. Beside them RxC_INSERTS.PRQ and .PRQ_REJ (Table 2-109 umasks).
     * The queue-agnostic REQ_Q0/Q1_RETRY events read 0 on this part against a
     * known reject reference (bw_pmon.h), so the per-queue events are used. */
    [PASS_O] = { "prq_reject", {
        { "prq0_rej",      CHA_EV_RxC_PRQ0_REJECT, 0xFF,               0 },
        { "prq1_rej",      CHA_EV_RxC_PRQ1_REJECT, 0xFE,               0 },
        { "rxc_ins_prq",   CHA_EV_RxC_INSERTS,     UM_RXC_INS_PRQ,     0 },
        { "rxc_ins_prqrej",CHA_EV_RxC_INSERTS,     UM_RXC_INS_PRQ_REJ, 0 },
    }, 4 },
    /* ── the breakdown_tor_residency trio (ds 2026-09-03 §4.2 Phase 0) ──────
     * The two latency-breakdown figures want ONE residency per bar, from one
     * run, one CHA, one pinned uncore -- and Path 4 wants TWO per bar (the
     * requester socket's entry and the far home's). PASS_J/K/N already cover
     * three narrow classes; these three close the gaps they leave:
     *
     *   PASS_P  RRQ, ANY opcode  -- the FAR HOME's entry on Path 4. PASS_K is
     *           the same class opcode-matched to RdData (0x502), which a host
     *           WRITE (RdInvOwn 0x504) and a device write both miss, so it
     *           reads 0 on most Path-4 bars. NOFILT counts all of them.
     *   PASS_Q  iA, ANY request  -- the requester-side entry for a host bar.
     *           PASS_J is iA-miss-demand-read only: a store's RFO and a read
     *           that HITS the SF are both outside it, which is why the host
     *           write bars and the Path-1 diagonal bars have never had a
     *           residency. TOR_XTRA_IA (0xC001FF) drops the hit/miss and
     *           opcode qualifiers, so this counts every iA request; PASS_J
     *           stays as its demand-class twin (the ds §5 G6 consistency gate).
     *   PASS_R  IPQ            -- the incoming SNOOP's entry at the HOLDER
     *           socket, Path 3's nested pair. PASS_I's tor_ipq is the insert
     *           count only; occupancy is what turns it into a lifetime.
     *
     * All three are Little's law pairs: R_ns = occ/ins / f_uncore_GHz, so the
     * run MUST pin MSR 0x620 (the ds pins 0x1717 = 2.3 GHz) or the cycles are
     * not convertible. TOR_OCCUPANCY (0x36) is counter-0-only on this part, so
     * occupancy MUST be slot 0 -- same layout as PASS_J/K/N. The non-iA
     * classes here carry TOR_XTRA_NOFILT because that is the pairing this repo
     * has validated for them (PASS_I, gd_pmon.c) and it reads ~1 insert per op
     * on every corner of the 2026-09-03 run; plat_msr.h's EVICT note argues
     * that a pure queue-class filter could take ext 0 instead, which has NOT
     * been tried here -- do not swap it on that note alone.
     * TOR_OCCUPANCY.RRQ itself is undocumented but
     * measured alive (plat_msr.h TOR_UMASK_RRQ_OCC_UNDOC), so every RRQ
     * residency must be quoted with its own TOR_INSERTS.RRQ/op ~= 1. */
    [PASS_P] = { "tor_occ_rrq_any", {
        { "tor_occ_rrq_any", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ_OCC_UNDOC, TOR_EXT(TOR_XTRA_NOFILT) }, /* ctr0 */
        { "tor_ins_rrq_any", CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,           TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_clk_rrqa",    CHA_EV_CLOCKTICKS,    0,                       0                        },
    }, 3 },
    [PASS_Q] = { "tor_occ_ia_any", {
        { "tor_occ_ia_any", CHA_EV_TOR_OCCUPANCY, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA) }, /* ctr0 */
        { "tor_ins_ia_any", CHA_EV_TOR_INSERTS,   UM_TOR_IA, TOR_EXT(TOR_XTRA_IA) },
        { "tor_clk_iaa",    CHA_EV_CLOCKTICKS,    0,         0                    },
    }, 3 },
    [PASS_R] = { "tor_occ_ipq", {
        { "tor_occ_ipq", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IPQ, TOR_EXT(TOR_XTRA_NOFILT) }, /* ctr0 */
        { "tor_ins_ipq", CHA_EV_TOR_INSERTS,   TOR_UMASK_IPQ, TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_clk_ipq", CHA_EV_CLOCKTICKS,    0,             0                        },
    }, 3 },
    /* ── llc_breakdown_counters (ds 2026-09-11 s6.1) ──────────────────────
     * The LLC_LOOKUP request classes the llc_counter_smoke judged `alive`, in
     * the smoke's own encodings and slot names
     * (log/llc_counter_smoke/20260911_tier1/verdict.csv; run_llc.py refuses to
     * start when that file disagrees with this table): data reads, RFOs, and
     * write-type lookups from a LOCAL agent -- a core, and in the smoke the
     * device's own writes too (they never set the remote-non-snoop bit).  Any
     * state (umask 0xFF) and both homes, except llc_wr_manual_local, which is
     * the guide's WRITE_LOCAL (local home only) kept as the cross-check.
     * They count LOOKUPS, not lines: in the smoke a read stream's clean L2
     * victim is a `writes` lookup of its own. */
    [PASS_S] = { "llc_req", {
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
    /* These five passes make the LLC/SF mutation envelope explicit.  None is
     * named "SF update" because SPR exposes no event for every SF insert or
     * state write.  SF_EVICTION is a local-SF *capacity eviction* only; pair it
     * with PASS_F's SF-state lookups when inferring an SF transition.
     *
     * Likewise LLC_LOOKUP.WRITES is a request-class lookup, not proof that the
     * LLC data array was written.  LLC_VICTIMS and WB_PUSH_MTOI are kept beside
     * it so callers can distinguish a write-class request, a victim, and the
     * documented IDI WbPush destination.  The encodings mirror the hardware-
     * smoke groups in bw_pmon.c verbatim. */
    [PASS_T] = { "llc_wr_state", {
        { "llc_wr_any",  CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          LLC_XTRA_WR_ALL << LLC_XTRA_SHIFT },
        { "llc_wr_miss", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_I,
          LLC_XTRA_WR_ALL << LLC_XTRA_SHIFT },
        { "llc_wr_m",    CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_M,
          LLC_XTRA_WR_ALL << LLC_XTRA_SHIFT },
        { "llc_wr_es",   CHA_EV_LLC_LOOKUP,
          UM_LLC_LOOKUP_E | UM_LLC_LOOKUP_S,
          LLC_XTRA_WR_ALL << LLC_XTRA_SHIFT },
    }, 4 },
    [PASS_U] = { "llc_req_extra", {
        { "llc_wr_rnosnp", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          (LLC_XTRA_BIT_WRITES | LLC_XTRA_BIT_REMOTE_NOSNP | LLC_XTRA_HOM_BOTH)
              << LLC_XTRA_SHIFT },
        { "llc_wr_rsnp", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          (LLC_XTRA_BIT_WRITES | LLC_XTRA_BIT_REMOTE_SNP | LLC_XTRA_HOM_BOTH)
              << LLC_XTRA_SHIFT },
        { "llc_flush_any", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          LLC_XTRA_FLUSH_ALL << LLC_XTRA_SHIFT },
        { "llc_crd_any", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          LLC_XTRA_CRD_ALL << LLC_XTRA_SHIFT },
    }, 4 },
    [PASS_V] = { "sf_evict", {
        { "sf_evict_m",   CHA_EV_SF_EVICTION, UM_SF_EVICTION_M,   0 },
        { "sf_evict_e",   CHA_EV_SF_EVICTION, UM_SF_EVICTION_E,   0 },
        { "sf_evict_s",   CHA_EV_SF_EVICTION, UM_SF_EVICTION_S,   0 },
        { "sf_evict_any", CHA_EV_SF_EVICTION, UM_SF_EVICTION_ANY, 0 },
    }, 4 },
    [PASS_W] = { "llc_victims", {
        { "llc_vic_m",   CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_M,   0 },
        { "llc_vic_e",   CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_E,   0 },
        { "llc_vic_s",   CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_S,   0 },
        { "llc_vic_all", CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_ALL, 0 },
    }, 4 },
    [PASS_X] = { "wb_push", {
        { "wbpush_llc",        CHA_EV_WB_PUSH_MTOI, UM_WB_PUSH_LLC, 0 },
        { "wbpush_mem",        CHA_EV_WB_PUSH_MTOI, UM_WB_PUSH_MEM, 0 },
        { "tor_ins_ia_wbmtoi", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
          TOR_EXT(TOR_XTRA_IA_WBMTOI) },
        { "tor_ins_all_wb",    CHA_EV_TOR_INSERTS, TOR_UMASK_ALL,
          TOR_EXT(TOR_XTRA_NOFILT) },
    }, 4 },
};
#define SENT_ALL_PASS PASS_B
#define SENT_ALL_SLOT 3   /* snoops_sent_all -> home-CHA spike */

static void   stat_add(stat_t*s,uint64_t v){ if(!s->n){s->mn=s->mx=v;} else {if(v<s->mn)s->mn=v; if(v>s->mx)s->mx=v;} s->sum+=(double)v; s->sumsq+=(double)v*(double)v; s->n++; }
double stat_mean(const stat_t*s){ return s->n? s->sum/s->n : 0.0; }
/* libm-free sqrt (the test link rule has no -lm): Newton iteration. */
static double approx_sqrt(double x){ if(x<=0) return 0.0; double r=x>1.0?x:1.0; for(int k=0;k<40;k++) r=0.5*(r+x/r); return r; }
double stat_std(const stat_t*s){ if(s->n<2) return 0.0; double m=s->sum/s->n, var=s->sumsq/s->n-m*m; return approx_sqrt(var>0?var:0.0); }
char  *stat_fmt(const stat_t*s,char*b,size_t n){ snprintf(b,n,"%.1f[%lu,%lu]",stat_mean(s),(unsigned long)s->mn,(unsigned long)s->mx); return b; }

/* ── M2M PCICFG PMON: socket-level DRAM-read count ──────────────────────────
 * M2M IMC_READS (0x24, umask ALL 0x04 + xtra[33:32]=b11) counts the reads the
 * mesh side issues to the attached iMC — the live "home fetched DRAM" counter
 * (the CHA proxy 0x59 in PASS_L reads 0 on this SPR; iMC CAS adds scrub noise).
 * 4 boxes per socket at PCICFG D12-15:F0 DID 0x324A; register map (guide Table
 * 1-12): BOX_CTL 0x438, CTR0..3 0x440+8n (48b), CTL0..3 0x468+8n (64b, xtra in
 * the high dword). The GLOBAL freeze MSR 0x2ff0 gates these boxes exactly like
 * the CHA MSR counters (the perf-reads-0 gotcha), so arming once per replay
 * window and reading after inherits the CHA WORK/IDLE windowing for free.
 * Validated against the 4-arm sustained differential (one DRAM read per snooped
 * device read; log/events_verify/20260716_m2m_read_count/). */
#define M2M_PER_SOCK    4
#define M2M_DID         0x324a
#define M2M_BOX_CTL     0x438
#define M2M_CTR0        0x440
#define M2M_CTL0        0x468
#define M2M_EV_IMC_READS  0x24
#define M2M_UM_IMC_RD_ALL 0x04
#define M2M_XTRA_IMC_RD   0x3      /* CTL high dword: xtra[33:32]=b11 (".ALL") */
#define M2M_EV_IMC_WRITES 0x25     /* ctr1: writes M2M issues to the iMC */
#define M2M_UM_IMC_WR_ALL 0x10     /* perf umask 0x1810 = low 0x10 ...          */
#define M2M_XTRA_IMC_WR   0x18     /* ... + xtra 0x18; calibrated 2026-07-16:
                                    * 4-box sum == iMC CAS.WR on a memset load */
/* SPR unit-control layout (guide Fig 1-5, p13): frz=bit0 (WO), rst_ctrl=bit8,
 * rst_ctrs=bit9. NOT the legacy frz@8/rst@0-1 layout, and there is no counter
 * EN bit — counters run whenever box + global freeze are both clear. */
#define M2M_BOXCTL_RST    ((1u<<9)|(1u<<8))
#define M2M_BOXCTL_THAW   0u
static int g_m2m_fd[NSOCK][M2M_PER_SOCK];
static int g_m2m_n[NSOCK];
static int g_m2m_init;
static uint64_t g_m2m_win[NSOCK];    /* last window per-socket box sum: reads  */
static uint64_t g_m2m_win_wr[NSOCK]; /* ... writes (ctr1)                      */

static void m2m_open_all(void){
    if (g_m2m_init) return;
    g_m2m_init=1;
    for (int s=0;s<NSOCK;s++){ g_m2m_n[s]=0; for (int i=0;i<M2M_PER_SOCK;i++) g_m2m_fd[s][i]=-1; }
    DIR *d=opendir("/sys/bus/pci/devices"); if (!d) return;
    struct dirent *de;
    while ((de=readdir(d))!=NULL){
        if (de->d_name[0]=='.') continue;
        char path[300]; unsigned vend=0,did=0; int node=-1; FILE*f;
        snprintf(path,sizeof path,"/sys/bus/pci/devices/%s/vendor",de->d_name);
        if ((f=fopen(path,"r"))){ if(fscanf(f,"%x",&vend)!=1) vend=0; fclose(f); }
        snprintf(path,sizeof path,"/sys/bus/pci/devices/%s/device",de->d_name);
        if ((f=fopen(path,"r"))){ if(fscanf(f,"%x",&did)!=1) did=0; fclose(f); }
        if (vend!=0x8086 || did!=M2M_DID) continue;
        snprintf(path,sizeof path,"/sys/bus/pci/devices/%s/numa_node",de->d_name);
        if ((f=fopen(path,"r"))){ if(fscanf(f,"%d",&node)!=1) node=-1; fclose(f); }
        if (node<0 || node>=NSOCK || g_m2m_n[node]>=M2M_PER_SOCK) continue;
        snprintf(path,sizeof path,"/sys/bus/pci/devices/%s/config",de->d_name);
        int fd=open(path,O_RDWR);
        if (fd>=0) g_m2m_fd[node][g_m2m_n[node]++]=fd;
    }
    closedir(d);
    fprintf(stderr,"[m2m] boxes: S0=%d S1=%d%s\n",g_m2m_n[0],g_m2m_n[1],
            (g_m2m_n[0]==M2M_PER_SOCK&&g_m2m_n[1]==M2M_PER_SOCK)?"":" (INCOMPLETE — m2m_rd degraded)");
}
static void m2m_w32(int fd,off_t off,uint32_t v){ if (pwrite(fd,&v,4,off)!=4) {/*best effort*/} }
/* reset + program IMC_READS.ALL on ctr0 of every box (call while globally frozen) */
static void m2m_arm(void){
    for (int s=0;s<NSOCK;s++) for (int i=0;i<g_m2m_n[s];i++){
        int fd=g_m2m_fd[s][i];
        m2m_w32(fd,M2M_BOX_CTL,M2M_BOXCTL_RST);   /* rst counters+control (WO, self-clear) */
        m2m_w32(fd,M2M_CTL0,   (uint32_t)M2M_EV_IMC_READS
                             | ((uint32_t)M2M_UM_IMC_RD_ALL<<PMON_CTL_UMASK_SHIFT));
        m2m_w32(fd,M2M_CTL0+4, M2M_XTRA_IMC_RD);
        m2m_w32(fd,M2M_CTL0+8, (uint32_t)M2M_EV_IMC_WRITES        /* ctl1 */
                             | ((uint32_t)M2M_UM_IMC_WR_ALL<<PMON_CTL_UMASK_SHIFT));
        m2m_w32(fd,M2M_CTL0+12,M2M_XTRA_IMC_WR);
        m2m_w32(fd,M2M_BOX_CTL,M2M_BOXCTL_THAW);  /* frz=0: only the global freeze gates */
    }
}
static uint64_t m2m_read_sock_ctr(int s,off_t ctr){
    uint64_t sum=0;
    for (int i=0;i<g_m2m_n[s];i++){
        uint64_t v=0;
        if (pread(g_m2m_fd[s][i],&v,8,ctr)==8) sum += v & ((1ULL<<48)-1);
    }
    return sum;
}

/* ── iMC CAS_COUNT.RD via perf_event_open ───────────────────────────────────
 * The SPR iMC PMON is an MMIO box (no PCICFG/MSR path), so the kernel perf
 * driver does the mapping: open `uncore_imc_N/event=0x05,umask=0xcf/` once per
 * box per socket (cpumask "0,32") and DELTA-READ around the same replay
 * windows. The global freeze MSR 0x2ff0 gates these counters too (the
 * perf-reads-0 gotcha), so a base snapshot taken while frozen at window start
 * and a read at window end bracket exactly the unfrozen op traffic — identical
 * windowing to the CHA/M2M figures. iMC CAS counts DRAM COLUMN commands (CAS,
 * not ACT row-activates): on this box one 64 B demand read = ONE read CAS
 * (nc corner: m2m 1.08 vs cas 1.12/op), and umask 0xcf INCLUDES underfill
 * reads — the read half of a partial-write read-modify-write (e.g. the
 * ECC/dir-update write re-reading the line) — plus scrub ambient. So
 * cas_rd − m2m_rd ≈ the iMC-internal dir-maintenance reads. */
#define IMC_MAX_FD 16
/* three CAS_COUNT views per box (Table 2-138): RD 0xcf (all reads, incl.
 * underfills), WR 0xf0 (all writes), RD_UNDERFILL 0xc4 (only the read half of
 * partial-write read-modify-writes — e.g. the posted dir/ECC-update write
 * re-reading the line; PCH0|PCH1 bits 0xc0 select both pseudo-channels). */
#define IMC_NEV 3
static const uint64_t IMC_UM[IMC_NEV]={0xcf,0xf0,0xc4};
static int      g_imcfd[NSOCK][IMC_NEV][IMC_MAX_FD];
static int      g_imcfd_n[NSOCK];                    /* boxes per socket (same for all evs) */
static uint64_t g_imc_base[NSOCK][IMC_NEV][IMC_MAX_FD];
static uint64_t g_imc_win[NSOCK][IMC_NEV];  /* last window per-socket CAS deltas */
static int      g_imc_init;

static void imc_perf_open_all(void){
    if (g_imc_init) return;
    g_imc_init=1;
    g_imcfd_n[0]=g_imcfd_n[1]=0;
    for (int b=0;b<IMC_MAX_FD;b++){
        char path[128]; FILE*f;
        snprintf(path,sizeof path,"/sys/bus/event_source/devices/uncore_imc_%d/type",b);
        if (!(f=fopen(path,"r"))) break;               /* boxes are contiguous */
        int type=0; if (fscanf(f,"%d",&type)!=1) type=0; fclose(f);
        if (!type) continue;
        int cpus[NSOCK]={0,32};                        /* cpumask "cpu0,cpu1" (one per socket) */
        snprintf(path,sizeof path,"/sys/bus/event_source/devices/uncore_imc_%d/cpumask",b);
        if ((f=fopen(path,"r"))){ if(fscanf(f,"%d,%d",&cpus[0],&cpus[1])!=2){cpus[0]=0;cpus[1]=32;} fclose(f); }
        for (int k=0;k<NSOCK;k++){
            int s=(cpus[k]>=32)?1:0;                   /* socket of this cpumask cpu */
            if (g_imcfd_n[s]>=IMC_MAX_FD) continue;
            int got=0;
            for (int e=0;e<IMC_NEV;e++){
                struct perf_event_attr at; memset(&at,0,sizeof at);
                at.type=(uint32_t)type; at.size=sizeof at;
                at.config=0x05ULL|(IMC_UM[e]<<8);      /* CAS_COUNT.<view> */
                long fd=syscall(SYS_perf_event_open,&at,-1,cpus[k],-1,0);
                g_imcfd[s][e][g_imcfd_n[s]]=(fd>=0)?(int)fd:-1;
                if (fd>=0) got++;
            }
            if (got) g_imcfd_n[s]++;
        }
    }
    fprintf(stderr,"[imc] perf CAS boxes (rd/wr/rd_uf each): S0=%d S1=%d%s\n",
            g_imcfd_n[0],g_imcfd_n[1],
            (g_imcfd_n[0]&&g_imcfd_n[1])?"":" (MISSING — imc_cas_* degraded)");
}
/* snapshot at window start (while globally frozen) */
static void imc_snap(void){
    for (int s=0;s<NSOCK;s++)
        for (int e=0;e<IMC_NEV;e++)
            for (int i=0;i<g_imcfd_n[s];i++){
                uint64_t v=0; int fd=g_imcfd[s][e][i];
                if (fd<0 || read(fd,&v,sizeof v)!=(ssize_t)sizeof v) v=0;
                g_imc_base[s][e][i]=v;
            }
}
/* close at window end (frozen again): per-socket delta sums since imc_snap */
static void imc_win_close(void){
    for (int s=0;s<NSOCK;s++)
        for (int e=0;e<IMC_NEV;e++){
            uint64_t sum=0;
            for (int i=0;i<g_imcfd_n[s];i++){
                uint64_t v=0; int fd=g_imcfd[s][e][i];
                if (fd>=0 && read(fd,&v,sizeof v)==(ssize_t)sizeof v && v>=g_imc_base[s][e][i])
                    sum += v-g_imc_base[s][e][i];
            }
            g_imc_win[s][e]=sum;
        }
}

#define CHA_CTL_SLOT(slot) ((uint32_t)(CHA_CTRL_OFFSET + (slot)))
#define CHA_CTR_SLOT(slot) ((uint32_t)(CHA_CTR_OFFSET  + (slot)))

/* Program pass p's counters on every CHA of fd; counters reset to 0; leaves frozen. */
static int program_pass(int fd, const pass_t *p){
    int active = 0;
    pmon_freeze_all(fd, 1);
    for (int i = 0; i < NUM_CHA; i++) {
        uint32_t base = CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE;
        pmon_reset_controls(fd, base + CHA_UNIT_CTRL_OFFSET);
        pmon_reset_counters(fd, base + CHA_UNIT_CTRL_OFFSET);
        for (int e = 0; e < p->n; e++) {
            uint64_t ctl = 0;
            ctl |= ((uint64_t)p->ev[e].event << PMON_CTL_EV_SEL_SHIFT) & PMON_CTL_EV_SEL_MASK;
            ctl |= ((uint64_t)p->ev[e].umask << PMON_CTL_UMASK_SHIFT)  & PMON_CTL_UMASK_MASK;
            ctl |= p->ev[e].ext;   /* extended umask[57:32]: LLC_LOOKUP request filter */
            ctl |= PMON_CTL_RST_MASK;
            write_msr(fd, base + CHA_CTL_SLOT(e), ctl);
        }
        if (read_msr(fd, base + CHA_CTL_SLOT(0)) != 0) active++;
    }
    return active;
}

/* Read every CHA's counters for pass p into out[NUM_CHA][MAX_EVENTS]. */
static void read_pass(int fd, const pass_t *p, uint64_t out[NUM_CHA][MAX_EVENTS]){
    for (int i = 0; i < NUM_CHA; i++) {
        uint32_t base = CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE;
        for (int e = 0; e < p->n; e++)
            out[i][e] = read_msr(fd, base + CHA_CTR_SLOT(e));
        for (int e = p->n; e < MAX_EVENTS; e++)
            out[i][e] = 0;
    }
}

/* IDLE-window stand-in for the omitted measured op (see baseline note below):
 * a CPU-only spin that issues NO memory traffic, sized ~per ops of wall time so
 * the IDLE window roughly tracks WORK's length while contributing ~0 coherence
 * events to subtract. Volatile sink defeats dead-code elimination. */
static volatile uint64_t g_idle_sink;
/* DURATION-MATCHED IDLE (--pmon-idle matched).
 *
 * WORK-IDLE only removes the background if both windows are open for the same
 * length of time, because background traffic accumulates with TIME, not with
 * ops. The fixed 200 ns/op budget below silently violates that for any DEVICE
 * op: a device op's shutter-open time is a full MMIO round trip (tens of
 * register accesses, a poll loop), which is orders of magnitude more than
 * 200 ns. The WORK window therefore collects orders of magnitude more
 * background than the IDLE window, and the subtraction removes almost none of
 * it. That defect is invisible on a quiet counter (sf_s ambient is ~0.1/op, so
 * there is nothing to subtract) and fatal on a busy one -- it is why the
 * DirtyEvict corner could not be resolved. See
 * doc/opened_issues/device_flush/flush_latency.md 7.4b.
 *
 * The fix is to spin for the time the WORK window ACTUALLY took. The PMON
 * replay is a separate phase from the timed latency phase, so nothing here has
 * to preserve latency fidelity -- the IDLE arm only has to hold the shutter
 * open for the same duration while generating no coherence traffic.
 *
 * g_work_ticks_* are filled by the WORK pass and consumed by the IDLE pass of
 * the SAME rep and pass (pmon_phase runs WORK then IDLE back to back), so the
 * duration is always fresh. */
static uint64_t g_work_ticks_sum = 0;
static int      g_work_ticks_n   = 0;

static void work_ticks_reset(void){ g_work_ticks_sum = 0; g_work_ticks_n = 0; }
static void work_ticks_add(uint64_t t){ g_work_ticks_sum += t; g_work_ticks_n++; }

static void spin_ticks(uint64_t budget){
    uint64_t t0 = host_tsc_begin(); uint64_t spins = 0;
    while (host_tsc_end(t0) < budget){ _mm_pause(); spins++; }
    g_idle_sink = spins;
}

/* ACTIVITY-matched idle: does the IDLE arm run the real op, or spin?
 *
 * Matching the DURATION fixes the memory-side ambient but not the core-side.
 * During WORK the host core spins on an MMIO poll loop, which issues iA
 * requests; a _mm_pause spin does not, so core-activity counters (tor_ia_*) are
 * made WORSE by duration-matching alone -- measured, tor_ia_hit 0.86 -> 11.74
 * on a busy CHA (log/device_flush_ab/noisy/).
 *
 * The cure is for IDLE to issue the SAME op, arranged so it does no coherence
 * work. That needs a start state on which the op is provably free, and exactly
 * one op has one: a FLUSH of an already-invalid line is a true no-op -- 97 ns
 * on all three homes and ZERO CLST state-change beats over 64 measured flushes
 * (doc/opened_issues/device_flush/flush_latency.md 2.1). So the IDLE arm builds
 * state I and runs the same flush: same MMIO, same task count, same duration,
 * no coherence work.
 *
 * Deliberately NOT extended to reads and writes. There is no state that makes
 * them free -- constructing I and then reading is a full miss, i.e. MORE work
 * than the corner under test, which would over-subtract catastrophically. Those
 * ops keep the duration-matched spin and keep the tor_ia_* caveat with it. */
static int idle_is_activity_matched(const cfg_t *c, int xsock)
{
    return !xsock && c->pmon_idle_matched && is_dev(c->op_node) && c->op == OP_F;
}

/* @per is the op count of THIS window; @matched selects the duration source. */
static void replay_idle_wait_mode(int per, int matched){
    if (matched && g_work_ticks_n > 0){
        spin_ticks(g_work_ticks_sum / (uint64_t)g_work_ticks_n);
        return;
    }
    double tpns = host_timer_tsc_per_ns();
    spin_ticks((uint64_t)((double)per * 200.0 * (tpns>0?tpns:2.0)));   /* ~200 ns/op */
}

/* Replay pass p, counting ONLY the measured op (seeding runs while PMON frozen).
 *   xsock=1 -> WORK : establish the start state, then run the op on op_node.
 *   xsock=0 -> IDLE : establish the SAME start state, then OMIT the op (a matched
 *                     CPU-only wait, replay_idle_wait). Net=WORK-IDLE then isolates
 *                     the op's own coherence traffic on the established state -- the
 *                     construction (seeded while frozen) and steady background cancel.
 * Both windows seed the identical cfg/page, so NUMA placement and warm cache/
 * directory state match (no cold-vs-warm or local-vs-remote contamination).
 * Fills ctr[socket][CHA][slot]. */
/* --pmon-dump: the open-shutter TSC ticks of the window just replayed (either
 * arm), summed over its unfrozen sub-windows. Read by pmon_phase right after
 * each replay; touched only when the dump is on. */
static uint64_t g_win_ticks;

static void replay_window(const cfg_t*c,dev_ctx_t*dev,int fd[NSOCK],const pass_t*p,int xsock,
                          rng_t*rng,uint64_t ctr[NSOCK][NUM_CHA][MAX_EVENTS]){
    /* Fresh per WORK pass: the IDLE pass that follows must reproduce THIS
     * pass's duration, not one accumulated across passes and reps. */
    if (xsock) work_ticks_reset();
    g_win_ticks = 0;
    for (int s=0;s<NSOCK;s++) if (fd[s]>=0) program_pass(fd[s],p);   /* reset+program, leaves frozen */
    m2m_arm();                       /* globally frozen: M2M sits armed at 0 */
    imc_snap();                      /* iMC CAS base snapshot (frozen)        */
    int per=c->iters<(int)LINES_PER_PAGE?c->iters:(int)LINES_PER_PAGE;
    int subtests=c->tests*pages_needed(c);
    for (int t=0;t<subtests;t++){
        page_t pg; if (page_alloc2(&pg,c,dev,t)!=0){ fprintf(stderr,"replay: page_alloc failed (subtest %d)\n",t); continue; }
        int perm[LINES_PER_PAGE]; fill_order(perm,per,rng,c->sweep_mode);
        int bat = dev_batched(c);
        int act_idle = idle_is_activity_matched(c, xsock);
        /* ACTIVITY-matched idle (see act_idle below): the IDLE arm constructs
         * state I instead of the corner's start state, so the very same op it
         * then runs is a no-op. */
        cfg_t icfg = *c; icfg.start_state = ST_I;
        const cfg_t *sc = act_idle ? &icfg : c;
        /* establish the start state (frozen -> uncounted) in BOTH WORK and IDLE */
        if (is_dev(c->start_node)){
            if (bat) dev_seed_page(dev,sc,pg.phys,(uint32_t)per);
            else for (int k=0;k<per;k++) dev_seed_line(dev,sc,pg.phys+(uintptr_t)perm[k]*LINE_SIZE);
        } else {
            if (pre_store_active(sc))                /* --m-construct fwd: home-socket M first */
                pre_store_page(&pg,perm,per,t,pre_store_cpu(c));
            pin_cpu(node_cpu(c,c->start_node));
            for (int k=0;k<per;k++) seed_line_i(&pg,perm[k],t,c->start_state,c->i_construct);
            _mm_mfence();
            if (c->start_state==ST_S)       build_host_shared(dev,c,&pg,per);  /* E -> sole-sharer S */
            else if (c->start_state==ST_SD) host_share_with_dev(dev,c,&pg,per);/* E -> S + device S  */
        }
        int dev_op = is_dev(c->op_node);
        if (!dev_op) pin_cpu(op_cpu_of(c));
        for (int s=0;s<NSOCK;s++) if (fd[s]>=0) pmon_freeze_all(fd[s],0);   /* start counting */
        uint64_t w0 = host_tsc_begin();
        if (xsock || act_idle){
            if (dev_op){
                uint64_t ns;
                if (bat) (void)dev_measure_page(dev,c,pg.phys,(uint32_t)per,&ns);
                else for (int k=0;k<per;k++) (void)dev_measure_line(dev,c,pg.phys+(uintptr_t)perm[k]*LINE_SIZE,t,perm[k],&ns);
            } else {
                uint64_t v;
                for (int k=0;k<per;k++) (void)measure_line(&pg,perm[k],t,c->op,&v);
            }
            if (xsock) work_ticks_add(host_tsc_end(w0));   /* what IDLE must reproduce */
        } else {
            replay_idle_wait_mode(per, c->pmon_idle_matched);
        }
        if (c->pmon_dump) g_win_ticks += host_tsc_end(w0);
        for (int s=0;s<NSOCK;s++) if (fd[s]>=0) pmon_freeze_all(fd[s],1);
        page_free2(&pg);
    }
    imc_win_close();
    for (int s=0;s<NSOCK;s++){
        g_m2m_win[s]=m2m_read_sock_ctr(s,M2M_CTR0);
        g_m2m_win_wr[s]=m2m_read_sock_ctr(s,M2M_CTR0+8);
        if (fd[s]<0){ memset(ctr[s],0,sizeof(uint64_t)*NUM_CHA*MAX_EVENTS); continue; }
        read_pass(fd[s],p,ctr[s]);
    }
}

stat_t g_net[NPASS][MAX_EVENTS][3];   /* [0]=S0 [1]=S1 [2]=both : net mean[min,max] */
/* the socket-global DRAM-counter figures (M2M PCICFG + iMC perf), one WORK-IDLE
 * net sample per (pass,rep) window — pass-independent, so NPASS*reps samples */
stat_t g_xtra_net[NXTRA][3];
static void xtra_window(uint64_t out[NXTRA][NSOCK]){
    for (int s=0;s<NSOCK;s++){
        out[0][s]=g_m2m_win[s];    out[1][s]=g_m2m_win_wr[s];
        out[2][s]=g_imc_win[s][0]; out[3][s]=g_imc_win[s][1]; out[4][s]=g_imc_win[s][2];
    }
}
stat_t g_spike[NSOCK];                /* home-CHA snoops_sent_all spike per socket   */
int    g_spike_cha[NSOCK];
stat_t g_top[NPASS][MAX_EVENTS][NSOCK];   /* per-figure hottest-CHA net, stat over reps */
int    g_top_cha[NPASS][MAX_EVENTS][NSOCK];
/* CALIBRATED fixed home CHA: per (pass,e,socket,CHA) net stat over reps. After the
 * rep loop the home CHA = argmax_i mean(g_cha[..][i]); WORK-IDLE cancels ambient so
 * only the line's home CHA keeps a positive mean. Reading that ONE fixed CHA every
 * rep has no per-rep-argmax max-of-noise bias (unlike g_top). ~2.5 MB in BSS. */
stat_t g_cha[NPASS][MAX_EVENTS][NSOCK][NUM_CHA];
/* PA->CHA hash localization (--pmon-cha-calib): the line's home CHA, found once
 * per corner by HAMMERING the test line (read+clflush) and taking argmax of
 * TOR_INSERTS.IA per CHA on the home socket -- the empirical hash readout
 * cha_hash_probe uses. Deterministic and strong (K inserts on the home CHA, ~0
 * elsewhere), unlike voting on the weak 1-op figures. -1 = no clear winner ->
 * the report falls back to the vote (e.g. HDM, where a host hammer can't pin it). */
int g_home_sock=-1, g_home_cha=-1;
#define CALIB_HAMMER 512
static const pass_t g_calib_pass = { "calib", {
    { "tor_ia", CHA_EV_TOR_INSERTS, UM_TOR_IA, TOR_EXT(TOR_XTRA_IA) } }, 1 };

static void calibrate_home_cha(const cfg_t*c,dev_ctx_t*dev,int fd[NSOCK]){
    int hs=(c->home==LOC_S0)?0:1;            /* home socket: S0->0, S1/HDM->1 */
    g_home_sock=hs; g_home_cha=-1;
    /* --cha-pin: skip the hammer and name the slice outright.
     *
     * The hammer finds whichever CHA the freshly allocated page happens to hash
     * to, and every corner runs as its own process with its own page -- so a
     * sweep's corners land on DIFFERENT slices and their ambient levels are not
     * comparable. That is fine while the signal dwarfs the ambient and fatal
     * otherwise (doc/opened_issues/device_flush/flush_latency.md 7.4b). Pinning
     * the slice puts every corner on one, which is the only way corner-vs-corner
     * differencing is an ambient-matched control rather than an assumption.
     * Only meaningful together with --cha-bucket: the bucket is what relocates
     * the MEASURED lines onto the named slice. */
    if (c->cha_pin>=0){ g_home_cha=c->cha_pin; return; }
    int hcpu=node_cpu(c,(c->home==LOC_S0)?LOC_S0:LOC_S1);
    if (fd[hs]<0 || hcpu<0) return;
    page_t pg; if (page_alloc2(&pg,c,dev,0)!=0) return;  /* same (stable) PA as the measurement */
    program_pass(fd[hs],&g_calib_pass);
    pin_cpu(hcpu);
    volatile uint64_t *va=(volatile uint64_t*)pg.base;   /* line 0 of the page */
    pmon_freeze_all(fd[hs],0);
    cha_sieve_hammer_loop(va,CALIB_HAMMER);
    pmon_freeze_all(fd[hs],1);
    uint64_t ctr[NUM_CHA][MAX_EVENTS]; read_pass(fd[hs],&g_calib_pass,ctr);
    /* argmax + "the home CHA must clearly dominate the hammer" gate: the L2
     * sieve owns both, so this file no longer carries its own copy. Gate
     * unchanged: best >= K/4 AND best >= 2*second, else fall back to the vote. */
    uint64_t col[NUM_CHA],best=0,second=0;
    for (int i=0;i<NUM_CHA;i++) col[i]=ctr[i][0];
    int bc=cha_sieve_pick(col,NUM_CHA,(uint64_t)(CALIB_HAMMER/4),2,&best,&second);
    if (bc>=0) g_home_cha=bc;
    page_free2(&pg);
}

/* Per-rep net at the calibrated home CHA (both sockets) -> robust TRIMMED stats:
 * drop the top/bottom TRIM_PCT% of reps so a single long-tail 0 doesn't sink the
 * [min] the clean filter keys on. The calib column then reports trimmed-mean[p10,p90].
 * MAX_REPS/TRIM_PCT defined near the top; trim %% overridable via --pmon-trim. */
uint64_t g_home_net[NPASS][MAX_EVENTS][NSOCK][MAX_REPS];
/* cmp_u64 (ascending uint64) is defined earlier in this file; reuse it. */
void trim_stats(const uint64_t*v,int n,int pct,double*tmean,double*plo,double*phi){
    if (n<=0){ *tmean=*plo=*phi=0; return; }
    uint64_t tmp[MAX_REPS]; if (n>MAX_REPS) n=MAX_REPS;
    memcpy(tmp,v,(size_t)n*sizeof(uint64_t));
    qsort(tmp,(size_t)n,sizeof(uint64_t),cmp_u64);
    int drop=(n*pct)/100, lo=drop, hi=n-1-drop;
    if (hi<lo){ lo=0; hi=n-1; }              /* too few to trim -> keep all */
    double s=0; for (int i=lo;i<=hi;i++) s+=(double)tmp[i];
    *tmean=s/(hi-lo+1); *plo=(double)tmp[lo]; *phi=(double)tmp[hi];
}

/* ── CHA bucket: N lines that all hash to the calibrated home CHA, measured in one
 * window so the CHA accumulates ~N events (single-CHA SNR boost). Built once per
 * corner after calibrate_home_cha(). Lines are page-views into one big buffer. */
#define MAX_BUCKET 64
#define BUCKET_PROBE_K 64        /* loads per probe-line to expose its home CHA */
typedef struct { page_t pg; int line; uint64_t pa; } bline_t;
static bline_t g_bucket[MAX_BUCKET];
int     g_bucket_n;
static char   *g_bucket_buf; static size_t g_bucket_bytes;          /* host home: one contiguous buffer */
static coh_buf_t *g_hdm_pages[256]; static int g_hdm_npages;        /* HDM home: M single-page coh_alloc bufs */

static void reset_all_counters(int fd){
    for (int i=0;i<NUM_CHA;i++){
        uint32_t base=CHA_PMON_MSR_ADDR_BASE+(uint32_t)i*CHA_PMON_MSR_STRIDE;
        pmon_reset_counters(fd, base + CHA_UNIT_CTRL_OFFSET);
    }
}
/* probe one line's home CHA (argmax TOR_INSERTS.IA over the home socket) */
static int probe_line_cha(int fd,volatile uint64_t*w){
    pmon_freeze_all(fd,1); reset_all_counters(fd); pmon_freeze_all(fd,0);
    cha_sieve_hammer_loop(w,BUCKET_PROBE_K);
    pmon_freeze_all(fd,1);
    uint64_t ctr[NUM_CHA][MAX_EVENTS]; read_pass(fd,&g_calib_pass,ctr);
    /* min_ratio = 0 keeps this caller's HISTORICAL gate: the bucket has only
     * ever required best >= K/4, with no runner-up test. Passing 2 here would
     * make the bucket stricter -- a behaviour change, not a refactor. */
    uint64_t col[NUM_CHA],best=0,second=0;
    for (int i=0;i<NUM_CHA;i++) col[i]=ctr[i][0];
    return cha_sieve_pick(col,NUM_CHA,(uint64_t)(BUCKET_PROBE_K/4),0,&best,&second);
}
/* The i-th bucket line's physical address; 0 outside [0,g_bucket_n). report.c
 * prints these into result.rpt so the reducer can check every measured line
 * really hashes to the pinned CHA (ds 2026-09-03 §5 G5). */
uint64_t bucket_pa_at(int i){ return (i>=0 && i<g_bucket_n) ? g_bucket[i].pa : 0; }
static void free_cha_bucket(void){
    if (g_bucket_buf){ munlock(g_bucket_buf,g_bucket_bytes); numa_free(g_bucket_buf,g_bucket_bytes); g_bucket_buf=NULL; }
    for (int i=0;i<g_hdm_npages;i++) coh_free(g_hdm_pages[i]);
    g_hdm_npages=0;
    /* keep g_bucket_n: the report (run after pmon_phase) needs it as the per-op ÷N
     * divisor; build_cha_bucket resets it to 0 at the start of the next corner. */
}
/* Collect N lines on g_home_cha from a fresh buffer on the home node. Host-DRAM (one
 * contiguous numa buffer) or HDM home (M single-page coh_alloc bufs -- COH_BUF_MAX is
 * 1 page; host loads/clflush reach HDM over CXL.mem). Host Sd / non-two_core S not
 * wired; device-start + host I/E/M (+two_core S) work. */
static int build_cha_bucket(const cfg_t*c,dev_ctx_t*dev,int fd[NSOCK]){
    g_bucket_n=0; g_bucket_buf=NULL; g_hdm_npages=0;
    if (g_home_cha<0)  { fprintf(stderr,"[bucket] no hammer home CHA; single-line.\n"); return -1; }
    if (!is_dev(c->start_node)){
        if (c->start_state==ST_SD){ fprintf(stderr,"[bucket] host Sd start unsupported; single-line.\n"); return -1; }
        if (c->start_state==ST_S && c->s_construct!=2){ fprintf(stderr,"[bucket] host-S bucket needs --s-construct two_core; single-line.\n"); return -1; }
    }
    int hs=g_home_sock; if (fd[hs]<0) return -1;
    int hdm=is_dev(c->home);
    int hnode=hdm?dev->hdm_node:node_numa(c,c->home), hcpu=node_cpu(c,(c->home==LOC_S0)?LOC_S0:LOC_S1);
    int N=c->cha_bucket; if (N>MAX_BUCKET) N=MAX_BUCKET;
    int M=N*4; if (M<48) M=48; if (M>256) M=256; if (hdm && M>64) M=64;   /* probe pages (HDM: per-page alloc) */
    static void *pgv[256]; static uint64_t pa[256];
    if (hdm){
        for (int p=0;p<M;p++){
            coh_buf_t *cb=coh_alloc(COH_ORIGIN_HDM,dev->hdm_node,PAGE_SIZE,-1,&dev->h);
            if (!cb){ M=p; break; }
            g_hdm_pages[g_hdm_npages++]=cb; pgv[p]=coh_buf_virt(cb); pa[p]=(uint64_t)coh_buf_phys(cb);
        }
        if (g_hdm_npages==0){ fprintf(stderr,"[bucket] HDM coh_alloc failed; single-line.\n"); return -1; }
        M=g_hdm_npages;
    } else {
        size_t bytes=(size_t)M*PAGE_SIZE;
        char *buf=numa_alloc_onnode(bytes,hnode);
        if (!buf) return -1;
        madvise(buf,bytes,MADV_NOHUGEPAGE); mlock(buf,bytes);
        g_bucket_buf=buf; g_bucket_bytes=bytes;
        for (int p=0;p<M;p++){ pgv[p]=buf+(size_t)p*PAGE_SIZE; pa[p]=virt_to_phys((char*)pgv[p]); }
    }
    for (int p=0;p<M;p++) for (int l=0;l<(int)LINES_PER_PAGE;l++){
        volatile uint64_t*w=(volatile uint64_t*)((char*)pgv[p]+(size_t)l*LINE_SIZE); *w=init_pat(0,l); _mm_clflush((void*)w); }
    _mm_mfence();
    pin_cpu(hcpu);
    program_pass(fd[hs],&g_calib_pass);
    int probed=0;
    for (int p=0;p<M && g_bucket_n<N;p++)
      for (int l=0;l<(int)LINES_PER_PAGE && g_bucket_n<N;l++){
        probed++;
        volatile uint64_t*w=(volatile uint64_t*)((char*)pgv[p]+(size_t)l*LINE_SIZE);
        if (probe_line_cha(fd[hs],w)==g_home_cha){
            bline_t*b=&g_bucket[g_bucket_n++];
            b->pg.base=pgv[p]; b->pg.phys=pa[p]; b->pg.node=hnode; b->pg.cbuf=NULL;
            b->line=l; b->pa=pa[p]+(uint64_t)l*LINE_SIZE;
        }
      }
    fprintf(stderr,"[bucket] CHA S%dC%d%s: collected %d/%d lines (probed %d of %d)\n",
            hs,g_home_cha,hdm?" (HDM)":"",g_bucket_n,N,probed,M*(int)LINES_PER_PAGE);
    if (g_bucket_n<N) fprintf(stderr,"[bucket] WARN under-filled (%d<%d); measuring with %d.\n",g_bucket_n,N,g_bucket_n);
    return g_bucket_n>0?0:-1;
}

/* one window over the whole bucket: construct start state on all N lines, then op
 * each (or matched idle wait). Fills ctr (home socket counts ~= N*per-op). */
static void replay_bucket(const cfg_t*c,dev_ctx_t*dev,int fd[NSOCK],const pass_t*p,int xsock,
                          uint64_t ctr[NSOCK][NUM_CHA][MAX_EVENTS]){
    if (xsock) work_ticks_reset();
    g_win_ticks = 0;
    for (int s=0;s<NSOCK;s++) if (fd[s]>=0) program_pass(fd[s],p);
    m2m_arm();                       /* globally frozen: M2M sits armed at 0 */
    imc_snap();                      /* iMC CAS base snapshot (frozen)        */
    int N=g_bucket_n;
    /* start each window COLD: clflush every bucket line (evicts the host copy, and
     * snoops out the device's copy) so the construct rebuilds from clean and each op
     * is a cold miss -- otherwise rep>1 hits in the host cache (no dir_lookup) and
     * the home-CHA net collapses. (The single-line path gets this via page_alloc2.) */
    for (int i=0;i<N;i++) _mm_clflush((const void*)line_word0(&g_bucket[i].pg,g_bucket[i].line));
    _mm_mfence();
    int act_idle = idle_is_activity_matched(c, xsock);
    cfg_t icfg = *c; icfg.start_state = ST_I;
    const cfg_t *sc = act_idle ? &icfg : c;   /* IDLE builds I so the op is a no-op */
    if (is_dev(c->start_node)){
        for (int i=0;i<N;i++) dev_seed_line(dev,sc,g_bucket[i].pa);
    } else {
        if (pre_store_active(sc)){                  /* --m-construct fwd: home-socket M first */
            const page_t *bp[MAX_BUCKET]; int bl[MAX_BUCKET], bt[MAX_BUCKET];
            for (int i=0;i<N;i++){ bp[i]=&g_bucket[i].pg; bl[i]=g_bucket[i].line; bt[i]=i; }
            pre_store_batch(bp,bl,bt,N,pre_store_cpu(c));
        }
        int keeper=node_cpu(c,c->start_node);
        pin_cpu(keeper);
        for (int i=0;i<N;i++) seed_line_i(&g_bucket[i].pg,g_bucket[i].line,i,c->start_state,c->i_construct);  /* I/E/M set here; S seeds keeper-E */
        _mm_mfence();
        if (c->start_state==ST_S){      /* two_core: co-sharer load downgrades keeper E->S */
            int cosh=node_cosharer(c,c->start_node);
            if (pin_cpu(cosh)==0){ uint64_t s=0; for (int i=0;i<N;i++) s+=*line_word0(&g_bucket[i].pg,g_bucket[i].line); ls_evict_sink+=s; _mm_mfence(); }
            pin_cpu(keeper);
        }
    }
    int dev_op=is_dev(c->op_node);
    if (!dev_op) pin_cpu(op_cpu_of(c));
    for (int s=0;s<NSOCK;s++) if (fd[s]>=0) pmon_freeze_all(fd[s],0);
    uint64_t w0 = host_tsc_begin();
    if (xsock || act_idle){
        if (dev_op){ uint64_t ns; for (int i=0;i<N;i++) (void)dev_measure_line(dev,c,g_bucket[i].pa,0,i,&ns); }
        else       { uint64_t v;  for (int i=0;i<N;i++) (void)measure_line(&g_bucket[i].pg,g_bucket[i].line,i,c->op,&v); }
        if (xsock) work_ticks_add(host_tsc_end(w0));
    } else replay_idle_wait_mode(N, c->pmon_idle_matched);
    if (c->pmon_dump) g_win_ticks += host_tsc_end(w0);
    for (int s=0;s<NSOCK;s++) if (fd[s]>=0) pmon_freeze_all(fd[s],1);
    imc_win_close();
    for (int s=0;s<NSOCK;s++){
        g_m2m_win[s]=m2m_read_sock_ctr(s,M2M_CTR0);
        g_m2m_win_wr[s]=m2m_read_sock_ctr(s,M2M_CTR0+8);
        if (fd[s]<0){ memset(ctr[s],0,sizeof(uint64_t)*NUM_CHA*MAX_EVENTS); continue; }
        read_pass(fd[s],p,ctr[s]);
    }
}

/* --pmon-dump (llc_breakdown_counters ds 2026-09-11 §12.3): every WORK/IDLE pair
 * as it was counted. The figures above clip a negative difference to 0, per CHA
 * and per rep -- right for "did the op cause this event", wrong for telling a
 * small positive signal from background. This file keeps WORK, IDLE and the
 * SIGNED difference for the pinned CHA on both sockets, and for the socket-summed
 * M2M/iMC figures. Every window starts from reset counters, so WORK and IDLE are
 * plain window counts and the difference needs no wrap handling. */
static FILE *dump_open(const cfg_t*c){
    char path[1200]; snprintf(path,sizeof(path),"%s/raw_pmon.csv",c->out_dir);
    FILE*f=fopen(path,"w");
    if (!f){ fprintf(stderr,"--pmon-dump: open %s: %s\n",path,strerror(errno)); return NULL; }
    fprintf(f,"schema_version,rep,pass_idx,pass,pair_id,kind,figure,slot,event,umask,ext,"
              "socket,instance,work,idle,net_signed,ops,idle_arm,work_ns,idle_ns\n");
    return f;
}
/* One PMON pair (pass @pass of PMON rep @rep): the pinned CHA's slots on both
 * sockets, then the socket figures. @raw = no IDLE arm ran: idle and net stay
 * empty (not 0). */
static void dump_pair(FILE*f,int rep,int pass,const pass_t*p,const int fd[NSOCK],
                      uint64_t cw[NSOCK][NUM_CHA][MAX_EVENTS],uint64_t ci[NSOCK][NUM_CHA][MAX_EVENTS],
                      uint64_t xw[NXTRA][NSOCK],uint64_t xi[NXTRA][NSOCK],
                      int raw,long ops,const char*arm,double work_ns,double idle_ns){
    int pair=rep*NPASS+pass;
    char tail[96]; snprintf(tail,sizeof(tail),"%ld,%s,%.1f,%.1f",ops,arm,work_ns,idle_ns);
    if (g_home_cha>=0)
        for (int e=0;e<p->n;e++) for (int s=0;s<NSOCK;s++){
            if (fd[s]<0) continue;
            const ev_t*ev=&p->ev[e];
            uint64_t w=cw[s][g_home_cha][e], d=ci[s][g_home_cha][e];
            fprintf(f,"1,%d,%d,%s,%d,cha,%s,%d,0x%02x,0x%02x,0x%llx,%d,C%d,%llu,",
                    rep,pass,p->name,pair,ev->name,e,ev->event,ev->umask,
                    (unsigned long long)ev->ext,s,g_home_cha,(unsigned long long)w);
            if (raw) fprintf(f,",,%s\n",tail);
            else     fprintf(f,"%llu,%lld,%s\n",(unsigned long long)d,(long long)w-(long long)d,tail);
        }
    for (int x=0;x<NXTRA;x++) for (int s=0;s<NSOCK;s++){
        uint64_t w=xw[x][s], d=xi[x][s];
        fprintf(f,"1,%d,%d,%s,%d,xtra,%s,,,,,%d,sock_sum,%llu,",
                rep,pass,p->name,pair,XTRA_NAME[x],s,(unsigned long long)w);
        if (raw) fprintf(f,",,%s\n",tail);
        else     fprintf(f,"%llu,%lld,%s\n",(unsigned long long)d,(long long)w-(long long)d,tail);
    }
}

void pmon_phase(const cfg_t*c,dev_ctx_t*dev,int fd[NSOCK],int reps,int raw){
    memset(g_net,0,sizeof(g_net)); memset(g_spike,0,sizeof(g_spike)); memset(g_top,0,sizeof(g_top));
    memset(g_xtra_net,0,sizeof(g_xtra_net)); m2m_open_all(); imc_perf_open_all();
    int use_bucket=0;
    if (c->pmon_cha_calib){ memset(g_cha,0,sizeof(g_cha)); memset(g_home_net,0,sizeof(g_home_net)); calibrate_home_cha(c,dev,fd);
        if (c->cha_bucket>0) use_bucket=(build_cha_bucket(c,dev,fd)==0); }
    g_spike_cha[0]=g_spike_cha[1]=-1;
    FILE *dump = c->pmon_dump ? dump_open(c) : NULL;
    const char *arm = raw ? "none" : idle_is_activity_matched(c,0) ? "activity"
                    : c->pmon_idle_matched ? "duration_matched" : "spin_200ns";
    int dper = c->iters<(int)LINES_PER_PAGE ? c->iters : (int)LINES_PER_PAGE;
    long dump_ops = use_bucket ? (long)g_bucket_n : (long)dper*c->tests*pages_needed(c);
    double tpns = host_timer_tsc_per_ns(); if (tpns<=0) tpns=2.0;
    for (int rep=0;rep<reps;rep++){
        rng_t rw={ (c->seed?c->seed:0xC0FFEEULL)+0x1000u*(unsigned)rep+1 };
        rng_t ri={ (c->seed?c->seed:0xC0FFEEULL)+0x2000u*(unsigned)rep+7 };
        for (int pass=0;pass<NPASS;pass++){
            const pass_t*p=&g_passes[pass];
            static uint64_t cw[NSOCK][NUM_CHA][MAX_EVENTS], ci[NSOCK][NUM_CHA][MAX_EVENTS];
            uint64_t xw[NXTRA][NSOCK]={{0}}, xi[NXTRA][NSOCK]={{0}};
            uint64_t wt=0, it=0;          /* --pmon-dump: each arm's open-shutter ticks */
            if (use_bucket){ replay_bucket(c,dev,fd,p,1,cw); xtra_window(xw); wt=g_win_ticks;
                             if(!raw){ replay_bucket(c,dev,fd,p,0,ci); xtra_window(xi); it=g_win_ticks; } else memset(ci,0,sizeof(ci)); }
            else {
            replay_window(c,dev,fd,p,1,&rw,cw); xtra_window(xw); wt=g_win_ticks;
            if (!raw){ replay_window(c,dev,fd,p,0,&ri,ci); xtra_window(xi); it=g_win_ticks; } else memset(ci,0,sizeof(ci));
            }
            for (int x=0;x<NXTRA;x++){   /* pass-independent: every work/idle pair is a sample */
                uint64_t n0=(xw[x][0]>xi[x][0])?xw[x][0]-xi[x][0]:0;
                uint64_t n1=(xw[x][1]>xi[x][1])?xw[x][1]-xi[x][1]:0;
                stat_add(&g_xtra_net[x][0],n0); stat_add(&g_xtra_net[x][1],n1);
                stat_add(&g_xtra_net[x][2],n0+n1);
            }
            if (dump) dump_pair(dump,rep,pass,p,fd,cw,ci,xw,xi,raw,dump_ops,arm,
                                (double)wt/tpns,(double)it/tpns);
            for (int e=0;e<p->n;e++){
                uint64_t nets[NSOCK]={0,0}; int topcha[NSOCK]={-1,-1}; uint64_t topnet[NSOCK]={0,0};
                for (int s=0;s<NSOCK;s++)
                    for (int i=0;i<NUM_CHA;i++){
                        uint64_t w=cw[s][i][e], d=ci[s][i][e];
                        uint64_t net=(w>d)?(w-d):0;
                        nets[s]+=net;
                        if (net>topnet[s]){ topnet[s]=net; topcha[s]=i; }
                        if (c->pmon_cha_calib){
                            stat_add(&g_cha[pass][e][s][i],net);
                            if (i==g_home_cha && rep<MAX_REPS) g_home_net[pass][e][s][rep]=net;
                        }
                    }
                stat_add(&g_net[pass][e][0],nets[0]);
                stat_add(&g_net[pass][e][1],nets[1]);
                stat_add(&g_net[pass][e][2],nets[0]+nets[1]);
                for (int s=0;s<NSOCK;s++){ stat_add(&g_top[pass][e][s],topnet[s]); g_top_cha[pass][e][s]=topcha[s]; }
                if (pass==SENT_ALL_PASS && e==SENT_ALL_SLOT)
                    for (int s=0;s<NSOCK;s++){ stat_add(&g_spike[s],topnet[s]); g_spike_cha[s]=topcha[s]; }
            }
        }
    }
    if (dump) fclose(dump);
    if (use_bucket) free_cha_bucket();
}
