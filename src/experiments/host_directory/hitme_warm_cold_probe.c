/**
 * File: src/experiments/host_directory/hitme_warm_cold_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   STEP 0 of event 05 (`HitMe lookup`,
 *   doc/opened_issues/events_verify/event_05_hitme_lookup.md §5): the
 *   CONSTRUCTION SEARCH. Before any warm-vs-cold latency cut can be trusted,
 *   we must prove we can put the home CHA's HitMe cache (directory cache for
 *   REMOTE-socket state) into a known hit / known miss state on demand. Intel
 *   documents the counters (SPR uncore PMON guide Tables 2-83..2-86) but NOT
 *   the entry-state transition table, so this tool enumerates candidate
 *   build sequences and lets HITME_* counters decide which ones work.
 *
 *   All HITME events count only REMOTE-socket requests at the home CHA, so
 *   every arm uses: home socket = --node (lines NUMA-alloc'd there), builder
 *   cpu on the home socket, requester cpu on the OTHER socket. Umask-anchored
 *   levers (Table 2-86):
 *     alloc:   UPDATE.RDINVOWN   "on RdInvOwn even if not RspFwdI*"
 *              -> host_prefetchw from the requester (clean-E, silent-evictable)
 *     alloc:   UPDATE.RSPFWDI_REM "local HitM/E received for a remote request"
 *              -> home-core M/E copy forwarded cross-socket to the requester
 *     absence: UPDATE.DEALLOCATE "deallocate HitMe reads without RspFwdI*"
 *              -> plain remote loads served from DRAM leave no entry
 *     cold:    capacity thrash — many remote prefetchw's to conflict lines
 *
 *   FIRST-RUN FINDINGS the current design encodes (2026-07-02 smoke):
 *     - HITME_MISS (0x60) and HITME_UPDATE (0x61) read 0 on this SPR even for
 *       flows that must miss/allocate -> treated as DEAD counters (cf. the
 *       dead llc_f / iMC 0x59). Miss is DERIVED: net(lookup) - net(hit).
 *     - Ambient remote traffic pollutes even a µs-shuttered window -> every
 *       counted window is paired with a matched-duration IDLE window on the
 *       same cpu and the report is WORK - IDLE (the oq3 methodology).
 *     - A single sequential >LLC stream (host_evict_self) does NOT displace
 *       lines from the SPR LLC (DRRIP stream resistance; timed loads stayed
 *       ~50 ns local). Silent drops here use evict_hard(): chunked sweeps
 *       with re-reference so the evictor looks reusable, plus a permuted
 *       visit order. Verify against the first_touch reference median.
 *
 *   Arms (E family: timed op = requester LOAD; S family: timed = requester
 *   STORE — an ownership/upgrade request against a cross-socket-Shared line):
 *     first_touch    no build; timed load on virgin lines. Calibrates the
 *                    guaranteed-remote median + guaranteed-cold hit rate.
 *     warm_e         pfw(S1)+load(S1), silent self-evict   -> HIT.EX_RDS?
 *     cold_e         load(S1), silent self-evict           -> hit ~0?
 *     warm_s_fwd     store(S0) -> load(S1) fwd -> load(S0) -> HIT.SHARED_OWNREQ?
 *     warm_s_pp      store(S1) -> load(S0) pullback        -> HIT.SHARED_OWNREQ?
 *     cold_s_noalloc load(S0)+evict(S0) -> load(S1) -> load(S0)  (same final
 *                    cross-socket-S state, built with NO alloc path touched)
 *     cold_s_thrash  warm_s_fwd build + N remote pfw thrash lines
 *
 *   Measurement: per-CHA MSR PMON with the freeze shutter (cha_hash_probe
 *   technique); 3 passes per arm re-running the same seeding:
 *     pass T  timed window:  LOOKUP.ANY / HIT.ANY / MISS.ANY / UPDATE.ANY
 *     pass C  timed window:  per-class HIT split + (dead) MISS classes
 *     pass B  BUILD window:  same slots as T, counted over the build steps
 *   Every (arm, pass, round) uses VIRGIN lines (clflush'd once from the home
 *   cpu at init) so no reset step is needed and no residual HitMe/directory
 *   state leaks between passes. TSC medians for the timed op are a preview;
 *   the real latency cut (TOR residency) is step 1, gated on these verdicts.
 *
 *   STEP 1 (--step1 / --step1-local) adds the HOME MEMORY-PATH passes MA/MB
 *   (2026-07-31). §5.2 left +17 ns unexplained: the HitMe-HIT arm is SLOWER
 *   end-to-end while its home TOR residency is 3-7 ns SHORTER, so the cost
 *   sits outside the home CHA's TOR entry. Two candidate mechanisms, both
 *   about the home's DRAM access, now instrumented at the M2M/iMC:
 *     (A) the hit makes the home read DRAM TWICE (a "turn back and re-read"
 *         after the directory decision) -> pass MA: M2M IMC_READS + iMC
 *         CAS_COUNT.RD must be ~+1/op on the warm arm. The CAS law
 *         (cas_rd == m2m_rd + m2m_wr, underfill 0/300 sweep corners) makes
 *         this a pure COUNT test.
 *     (B) the hit SUPPRESSES the speculative read that a miss would have
 *         issued in parallel -> pass MA: M2M PREFCAM_INSERTS should drop on
 *         the warm arm (the speculative read never enters the CAM), with
 *         PREFCAM_DEMAND_DROPS distinguishing "never issued" from
 *         "issued then squashed". This is the DRAM-upstream counter that
 *         event_07/08/09 §0 called the blind spot for lazy-vs-speculative.
 *     (C) the hit costs the fast M2M->UPI return path -> pass MB:
 *         DIRECT2UPI_NOT_TAKEN_DIRSTATE / DIRECT2UPI_TXN_OVERRIDE (SPR has
 *         no "D2UPI taken" event) + IMC_WRITES + M2M DIRECTORY_UPDATE.
 *   All five passes re-run the same interleaved warm/cold build, so the CHA
 *   gate (HITME_HIT on the remote pair, DIR_LOOKUP on the local pair) is
 *   reported inline with every memory-path number.
 *
 *   Usage:
 *     sudo bin/hitme_warm_cold_probe [--node 0] [--home-cpu N] [--req-cpu N]
 *          [--lines 64] [--rounds 16] [--evict-mb 96] [--thrash-lines 8192]
 *          [--arm all|name[,name...]]
 *   Unfreezes the global PMON freeze on exit (uncore-pmon-freeze gotcha).
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <immintrin.h>
#include <linux/perf_event.h>
#include <numa.h>
#include <numaif.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "exp.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#include "hitme_build_steps.h"
#include "hitme_maskscan_gf2.h"
#include "hitme_setcount_enum.h"

#define LINE_SIZE   64u
#define PAGE_SIZE   4096u
#define PAGE_2M     (2u * 1024u * 1024u)
#define MAX_SOCKETS PLAT_CHA_SOCKETS
#define NUM_SLOTS   PLAT_CHA_SLOTS

/* ---- ONE TARGET LINE PER PAGE (prefetch immunity) ----
 * With 64 contiguous lines in one page, the L2 prefetchers (incl. AMP, MSR
 * 0x1a4 bit 5 — plat_cpu_prefetch_disable writes 0x2f, not 0xf) pulled the whole
 * page during the sweep: every "remote" load measured 50 ns while the
 * prefetches did the actual remote reads (lookup/op stayed ~1 — first smoke
 * run). HW prefetchers do not cross a 4 KiB boundary, so one line per page
 * makes the timed sweep structurally unprefetchable. The in-page offset
 * rotates across 128 B pairs to spread L1/L2/LLC sets.
 * line_at:    the target line of slice-line L.
 * prewalk_at: a helper line in the SAME page, a different 128 B pair — read
 * it (shutter closed) to warm the TLB entry + cache the PTE line WITHOUT
 * touching the target, so a counted window sees no page-walk traffic. */
static inline char *line_at(char *slice, unsigned L)
{ return slice + (size_t)L * PAGE_SIZE + (size_t)(L & 31) * 128; }
static inline char *prewalk_at(char *slice, unsigned L)
{ return slice + (size_t)L * PAGE_SIZE + (((size_t)(L & 31) * 128 + 2048) & 4095); }

/* ---- PMON slot tables ----
 * ext carries the extended umask PRE-SHIFTED into ctl[57:32] (the
 * hitme_dir_probe idiom); HITME events need none, TOR filters do. */
/* The slot tables below are the plat_pmon_cha event descriptor, field for
 * field: { name, event, umask, umask_ext }. umask_ext is ALREADY SHIFTED into
 * ctl[57:32] by the caller (the TOR_XTRA_* constants are raw [57:32] values),
 * which is the convention plat_cha_program expects. Every table is preserved
 * verbatim -- an "obviously redundant" filter here is usually the difference
 * between a real count and a silent zero. */
typedef plat_cha_evt_t slot_t;

/* pass T (timed window) and pass B (build window) share this layout */
static const slot_t ANY_SLOTS[NUM_SLOTS] = {
    { "lookup_any", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    { "hit_any",    CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },
    { "miss_any",   CHA_EV_HITME_MISS,   UM_HITME_MISS_ANY,   0 },  /* dead? */
    { "upd_any",    CHA_EV_HITME_UPDATE, UM_HITME_UPD_ANY,    0 },  /* dead? */
};
/* class split, E family (timed op = remote LOAD) */
static const slot_t PASS_C_E_SLOTS[NUM_SLOTS] = {
    { "hit_ex_rds",   CHA_EV_HITME_HIT,    UM_HITME_HIT_EX_RDS,           0 },
    { "hit_sh_nonown",CHA_EV_HITME_HIT,    UM_HITME_HIT_SHARED_NONOWNREQ, 0 },
    { "hit_sh_own",   CHA_EV_HITME_HIT,    UM_HITME_HIT_SHARED_OWNREQ,    0 },
    { "hit_wb_any",   CHA_EV_HITME_HIT,
      UM_HITME_HIT_WBMTOE | UM_HITME_HIT_WBMTOI_OR_S,                    0 },
};
/* class split, S family (timed op = remote STORE = ownership/upgrade req) */
static const slot_t PASS_C_S_SLOTS[NUM_SLOTS] = {
    { "hit_sh_own",   CHA_EV_HITME_HIT,  UM_HITME_HIT_SHARED_OWNREQ,      0 },
    { "hit_sh_nonown",CHA_EV_HITME_HIT,  UM_HITME_HIT_SHARED_NONOWNREQ,   0 },
    { "hit_ex_rds",   CHA_EV_HITME_HIT,  UM_HITME_HIT_EX_RDS,             0 },
    { "lookup_read",  CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_READ,          0 },
};
enum { PASS_T = 0, PASS_C, PASS_B, NUM_PASSES };
static const char *PASS_DESC[NUM_PASSES] = {
    "T any-split,   timed window", "C class-split, timed window",
    "B any-split,   BUILD window" };

/* ---- STEP-1 memory-path slot tables (M2M PCICFG; instruments below) ----
 * SPR M2M event codes from the uncore PMON guide Table 2-235 (p211-213) and
 * the §2.7.5 unit-mask tables (p227-241). NOTE: there is NO "DIRECT2UPI
 * taken" event on this part — only the two NOT_TAKEN flavours and a
 * TXN_OVERRIDE count — so the fast return path is read off negatives. */
typedef struct { const char *name; uint8_t ev; uint8_t um; uint32_t xtra; } m2m_slot_t;

/* pass MEM-A: is there a second DRAM trip, or a suppressed speculative one? */
static const m2m_slot_t S1_M2M_A[NUM_SLOTS] = {
    { "imc_rd",   0x24, 0x04, 0x3 },  /* IMC_READS.ALL   (xtra b11 = both ch) */
    { "pref_ins", 0x56, 0x0F, 0   },  /* PREFCAM_INSERTS, XPT|UPI both ch     */
    { "pref_drp", 0x58, 0x0F, 0   },  /* PREFCAM_DEMAND_DROPS, same umask     */
    { "m2m_dlk",  0x20, 0x01, 0   },  /* DIRECTORY_LOOKUP.ANY                 */
};
/* pass MEM-B: the return path + the directory write side */
static const m2m_slot_t S1_M2M_B[NUM_SLOTS] = {
    { "imc_wr",   0x25, 0x10, 0x18 }, /* IMC_WRITES.ALL (calibrated encoding) */
    { "d2u_ntdir",0x1A, 0x07, 0   },  /* D2UPI_NOT_TAKEN_DIRSTATE, all 3 ext  */
    { "d2u_ovr",  0x1C, 0x03, 0   },  /* DIRECT2UPI_TXN_OVERRIDE, both ext    */
    { "m2m_dupd", 0x21, 0x01, 0x3 },  /* DIRECTORY_UPDATE HIT|MISS non-PMM    */
};

/* ---- STEP-1 slot tables (interleaved warm/cold TOR-residency cut) ----
 * The timed op is a REMOTE-socket read at the home CHA, so it lives in the
 * RRQ (TOR umask 0x40), NOT the IA queue. R1 filters the exact opcode
 * (RdData 0x502 via the composed TOR_XTRA_RRQ_RDDATA); R2 is the no-opcode
 * RRQ fallback in case the timed read arrives premorphed/as another opcode.
 * TOR_OCCUPANCY is counter-0-only (SPR) — keep it in slot 0. Slot 3 keeps
 * HITME_HIT inline so every residency number carries its own warm/cold
 * proof. EQV = the equivalence gates (§5: snoop + DIR behaviour must match
 * across arms or the latency delta is not HitMe's). */
static const slot_t S1_RES_RDDATA[NUM_SLOTS] = {
    { "tor_occ", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
      TOR_XTRA_RRQ_RDDATA << TOR_XTRA_SHIFT },
    { "tor_ins", CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
      TOR_XTRA_RRQ_RDDATA << TOR_XTRA_SHIFT },
    { "unc_clk", CHA_EV_CLOCKTICKS,    0, 0 },
    { "hit_any", CHA_EV_HITME_HIT,     UM_HITME_HIT_ANY, 0 },
};
static const slot_t S1_RES_NOFILT[NUM_SLOTS] = {
    { "tor_occ", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
      TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
    { "tor_ins", CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
      TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
    { "unc_clk", CHA_EV_CLOCKTICKS,    0, 0 },
    { "hit_any", CHA_EV_HITME_HIT,     UM_HITME_HIT_ANY, 0 },
};
static const slot_t S1_EQV[NUM_SLOTS] = {
    { "snp_sent",   CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "dir_snp",    CHA_EV_DIR_LOOKUP,  0x01, 0 },   /* Snoop Needed     */
    { "dir_nosnp",  CHA_EV_DIR_LOOKUP,  0x02, 0 },   /* Snoop Not Needed */
    { "hitme_lkup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
};
/* MEM passes: the CHA side only carries the warm/cold GATE here (slot 3 keeps
 * the gate event, same convention as the residency passes) — the payload is
 * the M2M/iMC tables above. */
static const slot_t S1_MEM_CHA[NUM_SLOTS] = {
    { "snp_sent",   CHA_EV_SNOOPS_SENT,  SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "dir_nosnp",  CHA_EV_DIR_LOOKUP,   0x02, 0 },
    { "hitme_lkup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    { "hit_any",    CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY, 0 },
};
/* MEM-C (2026-08-25, HitMe write-through question): the CHA side carries the
 * DIRECTORY WRITE split — DIR_UPDATE (0x54) is "multi-socket cacheline
 * directory state update memory writes issued from the HA pipe" (Table
 * 2-82), and it EXCLUDES writes that ride an EWB/IWB, so ~1/op here is a
 * pure directory write. Slot 3 keeps the warm/cold gate. The M2M/iMC side
 * re-arms table B (IMC_WRITES + iMC CAS_COUNT.WR) in the SAME window, so
 * the two write counters can be read against each other. Prediction:
 * write-through HitMe -> warm dir_upd ~= cold dir_upd ~= 1 on a
 * state-changing timed op; write-back -> warm ~= 0. */
static const slot_t S1_MEMC_CHA[NUM_SLOTS] = {
    { "dir_upd_ha",  CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_HA,  0 },
    { "dir_upd_tor", CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_TOR, 0 },
    { "dir_upd_any", CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_ANY, 0 },
    { "hit_any",     CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,  0 },
};
enum { S1P_RDDATA = 0, S1P_NOFILT, S1P_EQV, S1P_MEMA, S1P_MEMB, S1P_MEMC,
       S1_NUM_PASSES };
static const slot_t *S1_SLOTS[S1_NUM_PASSES] =
    { S1_RES_RDDATA, S1_RES_NOFILT, S1_EQV, S1_MEM_CHA, S1_MEM_CHA, S1_MEMC_CHA };
static const char *S1_DESC[S1_NUM_PASSES] = {
    "R1 TOR residency, RRQ+RdData filter", "R2 TOR residency, RRQ no-filter",
    "EQ equivalence gates (snoops/DIR)",
    "MA home memory path: DRAM reads + speculative-read CAM",
    "MB home return path: Direct2UPI refusals + dir writes",
    "MC directory-write side: CHA DIR_UPDATE split + iMC writes" };
/* which M2M table each pass arms (NULL = not a memory-path pass) */
static const m2m_slot_t *const S1_M2M[S1_NUM_PASSES] =
    { NULL, NULL, NULL, S1_M2M_A, S1_M2M_B, S1_M2M_B };

/* Case-B (local-requester) step-1 tables: the timed op is an IA demand read
 * at the home, so residency filters use the canonical IA encodings (already
 * cha_hash_probe-validated). Slot 3 = DIR_LOOKUP any — the inline warm/cold
 * gate for local requests (HITME_HIT is remote-only). */
static const slot_t S1L_RES_IA_DRD[NUM_SLOTS] = {
    { "tor_occ", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
      TOR_XTRA_IA_MISS_DRD << TOR_XTRA_SHIFT },
    { "tor_ins", CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
      TOR_XTRA_IA_MISS_DRD << TOR_XTRA_SHIFT },
    { "unc_clk", CHA_EV_CLOCKTICKS,    0, 0 },
    { "dir_lkup",CHA_EV_DIR_LOOKUP,    0x03, 0 },   /* snp|no_snp */
};
static const slot_t S1L_RES_IA[NUM_SLOTS] = {
    { "tor_occ", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
      TOR_XTRA_IA << TOR_XTRA_SHIFT },
    { "tor_ins", CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
      TOR_XTRA_IA << TOR_XTRA_SHIFT },
    { "unc_clk", CHA_EV_CLOCKTICKS,    0, 0 },
    { "dir_lkup",CHA_EV_DIR_LOOKUP,    0x03, 0 },
};
/* local-mode EQ adds OSB.LOCAL_READ: if the cold arm's snoop is launched
 * SPECULATIVELY (before the dir read returns), it counts as an OSB
 * broadcast — which would explain a zero ΔTSC despite the proven dir-lookup
 * elision (the dir was never gating the snoop on a 2-socket host). */
static const slot_t S1L_EQV[NUM_SLOTS] = {
    { "snp_sent",   CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "dir_snp",    CHA_EV_DIR_LOOKUP,  0x01, 0 },
    { "osb_lrd",    CHA_EV_OSB,         0x02, 0 },   /* OSB LOCAL_READ */
    { "hitme_lkup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
};
/* local-mode MEM gate: HITME_HIT is remote-only, so DIR_LOOKUP any is the
 * warm/cold discriminator (§5.3) */
static const slot_t S1L_MEM_CHA[NUM_SLOTS] = {
    { "snp_sent",   CHA_EV_SNOOPS_SENT,  SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "osb_lrd",    CHA_EV_OSB,          0x02, 0 },
    { "hitme_lkup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    { "dir_lkup",   CHA_EV_DIR_LOOKUP,   0x03, 0 },
};
/* local-mode MEM-C: DIR_UPDATE split with DIR_LOOKUP as the gate (the local
 * pair's timed op changes the directory state A(remote) -> S, so a
 * directory write is DUE on both arms; the question is whether the HitMe
 * hit absorbs it). */
static const slot_t S1L_MEMC_CHA[NUM_SLOTS] = {
    { "dir_upd_ha",  CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_HA,  0 },
    { "dir_upd_tor", CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_TOR, 0 },
    { "dir_upd_any", CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_ANY, 0 },
    { "dir_lkup",    CHA_EV_DIR_LOOKUP,   0x03, 0 },
};
static const slot_t *S1_LOCAL_SLOTS[S1_NUM_PASSES] =
    { S1L_RES_IA_DRD, S1L_RES_IA, S1L_EQV, S1L_MEM_CHA, S1L_MEM_CHA, S1L_MEMC_CHA };
static const char *S1_LOCAL_DESC[S1_NUM_PASSES] = {
    "R1 TOR residency, IA+MISS_DRD filter", "R2 TOR residency, IA all",
    "EQ equivalence gates (snoops/DIR)",
    "MA home memory path: DRAM reads + speculative-read CAM",
    "MB home return path: Direct2UPI refusals + dir writes",
    "MC directory-write side: CHA DIR_UPDATE split + iMC writes" };

/* ---- arms ----
 * step_t, arm_t, ARMS[] and HM_ARMS[] moved to hitme_build_steps.{c,h}
 * on 2026-08-22 so tests/unit/hitme_steps_test.c can pin the two-core
 * builder's step contract without root or the rig. Nothing about the
 * tables changed in the move; the v2 arms were appended there. */

/* ---- globals (PMON plumbing: one plat_cha handle for the whole process) ----
 * The hand-rolled g_fd / g_cha_active / program_socket / snap / delta block
 * this file used to carry is gone; plat_pmon_cha owns it. So is the local
 * d48() -- this file held the repo's ONLY correct 48-bit mask, and that mask is
 * now inside plat_cha_delta(), so keeping it here would mask twice. */
typedef int64_t tot_t[MAX_SOCKETS][PLAT_CHA_MAX][NUM_SLOTS];

static plat_cha_t *g_cha  = NULL;
static int g_nsock            = 0;
static int g_home_pkg = 0, g_home_cpu = -1, g_req_cpu = -1;  /* -1 = auto */
static char  *g_evict_buf[MAX_SOCKETS] = { NULL, NULL };  /* [pkg] */
static size_t g_evict_bytes = 0;

/* ---- the v2 construction context ---------------------------------------
 * Every field is inert while .on == 0, and the default-initialised struct IS
 * that state, so --hitme-setxways and --hitme-maskscan run byte-for-byte as
 * they did before this mode existed. When .on is set, four things change and
 * nothing else: who warms the victim, which core times the probe, which CHA
 * slots the probe window programs, and which cores build the candidates. */
#define RM_MAX_HOLDERS 16
typedef struct {
    int on;
    int probe_cpu;                  /* the timed load's core (= g_home_cpu) */
    int nholder;
    int holder[RM_MAX_HOLDERS];     /* far-socket cores that write candidates */
    int vict_has_holder;            /* victim construction leaves a remote M */
    const step_t *vict_build;       /* the victim construction being measured */
    const slot_t *probe_slots;      /* NULL = SMOKE_CHA_SLOTS                */
    const slot_t *wit_slots;        /* NULL = SX_WIT_SLOTS                   */
    const char   *wit_name[NUM_SLOTS];
} rm_ctx_t;
static rm_ctx_t g_rm_ctx;


/* ---- CLI (plat_cli option table; exp_init owns --out-dir/--dry-run) ----
 * g_home_cpu / g_req_cpu start at -1 = "first cpu of the socket"; resolved in
 * main against plat_cpu_first_of_pkg. --pmon-smoke ignores --arm/--step1*. */
static plat_report_t *g_rep = NULL;
static int      g_node          = 0;
static int      g_nlines        = 64;
static int      g_rounds        = 16;
static int      g_evict_mb      = 96;
static int      g_thrash_lines  = 8192;
static const char *g_arm_sel    = "all";
static int      g_step1         = 0;
static int      g_step1_local   = 0;
static int      g_pmon_smoke    = 0;
static int      g_no_pressure   = 0;
/* ---- --hitme-size / --hitme-ways (spec 2026-08-16-hitme-size-ways) ---- */
static int      g_hm_size       = 0;    /* Stage A: aggregate/stride capacity sweep */
static int      g_hm_ways       = 0;    /* Stage C: conflict shrink / apparent ways */
static int      g_hm_oracle     = 0;    /* diagnostic: candidate self-oracle */
static const char *g_hm_family  = "all";
static const char *g_hm_carm    = "all";
static const char *g_hm_sweep   = "0,65536,262144,1048576,4194304";
static int      g_hm_trials     = 7;
static int      g_hm_victims    = 64;
static int      g_hm_pool_lines = 131072;
static int      g_hm_target_cha = -1;  /* -1 = socket sum; >=0 = same-home-CHA bucket */
static int      g_hm_cand_evict = 0;   /* append a silent evict to the candidate build */
static int      g_hm_chunk      = 2048; /* candidate build chunk (lines); 0 = legacy phase-separated */
static int      g_hm_press_first = 0;  /* build candidates BEFORE the victim warm */
static int      g_hm_home_evict = 0;   /* cand-oracle: home-side evict_hard before the probe */
static int      g_hm_vkill      = 0;   /* POSITIVE CONTROL: home-touch the victims before the probe */
static int      g_hm_vkill_flush = 0;  /* POSITIVE CONTROL variant: home touch + home clflush */
static int      g_evict_one_node = 0;  /* opt out of the SNC-interleaved evict buffer (A/B only) */
static int      g_hm_no_mirror  = 0;   /* accepted placeholder; mirror is not implemented */
static int      g_hm_crossing_n = 0;   /* ways: known Stage-A crossing N (0 = search) */
/* ---- --hitme-setxways (spec 2026-08-22-hitme-setxways-reduction) ---- */
static int      g_sx            = 0;    /* Stage D: same (CHA,set) reduction */
static int      g_sx_set        = -1;   /* -1 = the window base's own set     */
static const char *g_sx_map_in  = NULL; /* addr_map.txt: VERIFIED set range   */
static const char *g_sx_setbits = "6:16";
static const char *g_sx_ladder  =
    "0,4,8,12,16,20,24,28,32,40,48,64,96,128,192,256,384";
static const char *g_sx_wit_evt = "tor_ia";
static const char *g_sx_ctrls   =
    "same_cha_other_set,same_set_other_cha,noalloc";
static double   g_sx_gate       = 0.85;
static int      g_sx_chunk      = 8;    /* << the home core's per-SET ways    */
static int      g_sx_k          = 1500; /* cha-probe hammer iterations        */
static int      g_sx_scan_reps  = 3;    /* majority vote per address          */
static int      g_sx_rand       = 64;   /* XOR-composition spot checks        */
static int      g_sx_nsample    = 16;   /* sample_cha_gate lines              */
static int      g_sx_shrink_reps= 0;    /* 0 = max(3, trials/3)               */
static int      g_sx_noreduce   = 0;
static int      g_sx_wit_dirupd = 0;    /* --witness-dir-update, see SX_WIT_SLOTS_DU */
static int      g_sx_sync_cha   = -1;   /* slice the two-core ticket homes to */
static int      g_sx_probe_cha  = -1;   /* the VICTIM's slice: where the oracle
                                         * is read. NOT g_hm_target_cha, which
                                         * the same_set_other_cha control moves
                                         * to aim the witness at another slice
                                         * -- moving both read the oracle at a
                                         * slice the victim does not live on and
                                         * returned a flat lookup=0 row. */

/* ---- --hitme-remote-m (spec 2026-08-22-hitme-remote-m-oracle) ----
 * v2 of the HitMe construction. v1 (warm_e_fwd) built the entry with a home
 * store + a remote forward + a silent remote evict, then probed from the
 * REMOTE socket; v2 builds it with ONE remote store and probes from the HOME
 * socket. See the spec's section 1 for the three problems that buys out of,
 * and section 1.3 for the one that matters most: v1's candidates were touched
 * by a home core, so they pressured the home socket's local SF at the same
 * time as HitMe and no control in that run could separate the two. v2's
 * candidates are never touched by a home core at all. */
#define RM_MAX_PRESS   16
static int      g_rm            = 0;
static const char *g_rm_holders = NULL;  /* NULL = first 4 cpus of the far pkg */
static int      g_rm_sample     = 8;     /* P1 candidates probed per K        */
static const char *g_rm_kalloc  = "8,16,24,32,48";
static const char *g_rm_press   = "0,2,4,8,16";
static const char *g_rm_phases  = "0,0.5,1,3,4";
static int      g_rm_press_mb   = 4096;  /* P2 pressure pool, MiB per socket  */
static int      g_rm_press_ms   = 1500;  /* P2 measured window per level, ms  */
static int      g_rm_wit_reps   = 5;     /* P0.5 builds medianed per event    */
static int      g_rm_alloc_reps = 3;     /* P1 builds per (K, sample group)   */
static int      g_rm_groups     = 3;     /* P1 sample groups across build order */
static int      g_rm_snpdiag    = 0;     /* P0 probe reads snoop-response class */
static int      g_rm_snpdiag2   = 0;     /* ... split RspI vs RspS instead     */
/* --hitme-setcount's construction (ds v4 section 3.1). alloc_m_rem is the one
 * that actually allocates on this part: the home store gives the remote RFO
 * something to be FORWARDED from, and only a forward allocates. alloc_fwd is
 * v1, kept to reproduce the 2026-08-23 runs. */
static const char *g_sc_construct = "alloc_m_rem";
static const step_t *g_sc_alloc, *g_sc_noalloc;
static const char   *g_sc_alloc_nm, *g_sc_noalloc_nm;

/* Stage E: the flip-mask class scan (spec 2026-08-22-hitme-class-maskscan). */
static int      g_ms            = 0;
static int      g_ms_k          = 32;   /* K for anchor / flip / self arms   */
static int      g_ms_reps       = 31;   /* formal repetitions                */
static int      g_ms_sreps      = 15;   /* screening repetitions             */
static const char *g_ms_list    = NULL; /* override the automatic mask set   */
static int      g_ms_bp2        = -1;   /* -1 = tset ^ 0x155                 */
static const char *g_ms_phases  = "1,2,3,4,5";
static const char *g_ms_kladder = NULL; /* "lo:hi", H-E diagnostic; off      */

/* Stage F: the set-count scan (spec 2026-08-22-hitme-set-count). Phase A
 * scans PA[29:17] inside the window, phase B exhausts the aliasing inside
 * PA[16:6] by filling every other set, phase C crosses 1 GiB windows for
 * PA[30+], phase D repeats A and B on other targets. */
static int      g_sc            = 0;
static const char *g_sc_phases  = "A,B";
static const char *g_sc_hibits  = "17-29";
static int      g_sc_k          = 32;   /* K for the flip / self arms       */
static const char *g_sc_randlad = "20,22,23,24,25,26,28";
static int      g_sc_fill_k     = -1;   /* MANDATORY -- an upstream result  */
static int      g_sc_fill_chunk = 2048;
static const char *g_sc_fillladder = NULL;   /* S' ladder, set counts       */
static int      g_sc_sample     = 48;   /* B3 candidates probed             */
static int      g_sc_groups     = 6;    /* B3 sample groups over build order*/
static int      g_sc_windows    = 0;    /* C1: extra 1 GiB windows          */
static int      g_sc_pool2m     = 0;    /* C2: 2 MiB pool pages             */
static int      g_sc_reps       = 31;
static int      g_sc_sreps      = 15;
static int      g_sc_fill_groups = 1;    /* B: disjoint set groups to sweep  */
static int      g_sc_cliff      = 0;    /* own-set depth base; 0 = fill_k   */
static const char *g_sc_rscope  = "arm";  /* per-trial reset scope          */
static const char *g_sc_targets = NULL; /* phase D: "cha:set,cha:set"       */
static uint64_t g_sc_seed       = UINT64_C(0x9E3779B97F4A7C15);

static const plat_opt_t OPTS[] = {
    { "node",         PLAT_OPT_INT,  &g_node,        "home NUMA node. Any node id: with SNC on, a socket has two, and the home PACKAGE is derived from the node cpus (node id != package id)" },
    { "home-cpu",     PLAT_OPT_INT,  &g_home_cpu,    "home-socket cpu (default: first cpu of --node)" },
    { "req-cpu",      PLAT_OPT_INT,  &g_req_cpu,     "remote-socket cpu (default: first cpu of the other socket)" },
    { "lines",        PLAT_OPT_INT,  &g_nlines,      "target lines per round" },
    { "rounds",       PLAT_OPT_INT,  &g_rounds,      "rounds per arm/pass (16 = smoke, 32 = confirm)" },
    { "evict-mb",     PLAT_OPT_INT,  &g_evict_mb,    "per-socket silent-evict buffer, MiB" },
    { "thrash-lines", PLAT_OPT_INT,  &g_thrash_lines,"cold_s_thrash remote prefetchw lines" },
    { "arm",          PLAT_OPT_STR,  &g_arm_sel,     "comma list of arms, or 'all'" },
    { "step1",        PLAT_OPT_FLAG, &g_step1,       "interleaved warm/cold TOR-residency cut" },
    { "step1-local",  PLAT_OPT_FLAG, &g_step1_local, "step1 with the local-requester pair" },
    { "pmon-smoke",   PLAT_OPT_FLAG, &g_pmon_smoke,  "HitMe PMON oracle smoke: cases A-D + gated mini pressure ladder" },
    { "no-pressure",  PLAT_OPT_FLAG, &g_no_pressure, "pmon-smoke: skip the mini pressure ladder even if A-D pass" },
    { "hitme-size",   PLAT_OPT_FLAG, &g_hm_size,     "HitMe capacity sweep (spec size/ways §4): victim survival vs candidate N" },
    { "hitme-ways",   PLAT_OPT_FLAG, &g_hm_ways,     "HitMe conflict shrink / apparent ways (spec §6; needs --target-cha >= 0)" },
    { "hitme-cand-oracle", PLAT_OPT_FLAG, &g_hm_oracle, "diagnostic: do Stage-A candidates hold HitMe entries? build N, probe head/mid/tail samples" },
    { "family",       PLAT_OPT_STR,  &g_hm_family,   "hitme-size/ways: linear_4k|same_4k_offset|same_2m_offset|stride_1|stride_2|stride_4|stride_8|stride_3|stride_17, comma list or 'all'" },
    { "candidate-arm",PLAT_OPT_STR,  &g_hm_carm,     "hitme-size/ways: alloc_fwd|noalloc_dram|home_touch_kill, comma list or 'all'" },
    { "sweep",        PLAT_OPT_STR,  &g_hm_sweep,    "hitme-size/ways: comma list of candidate entry counts N" },
    { "trials",       PLAT_OPT_INT,  &g_hm_trials,   "hitme-size/ways: independent trials per (N) (7 smoke, 15 confirm)" },
    { "victims",      PLAT_OPT_INT,  &g_hm_victims,  "hitme-size/ways: victim lines per trial" },
    { "pool-lines",   PLAT_OPT_INT,  &g_hm_pool_lines,"hitme-size/ways: calibration pool lines for --target-cha (must cover max sweep N x stride)" },
    { "target-cha",   PLAT_OPT_INT,  &g_hm_target_cha,"hitme-size/ways: -1 = socket sum; >=0 = same-home-CHA bucket from pool calibration" },
    { "candidate-evict", PLAT_OPT_FLAG, &g_hm_cand_evict, "hitme-size/ways: append a silent evict to the candidate build (control)" },
    { "cand-chunk",   PLAT_OPT_INT,  &g_hm_chunk,    "candidate build chunk in lines (store/load interleave; keep << home L2). 0 = legacy all-store-then-all-load" },
    { "press-first",  PLAT_OPT_FLAG, &g_hm_press_first, "hitme-size: build candidates BEFORE the victim warm (allocation-drop test: a full HitMe should refuse the victim alloc)" },
    { "oracle-home-evict", PLAT_OPT_FLAG, &g_hm_home_evict, "cand-oracle: run a HOME-side evict_hard after the build (dir-in-LLC test: LLC-resident entries should die)" },
    { "victim-kill",  PLAT_OPT_FLAG, &g_hm_vkill,    "hitme-size POSITIVE CONTROL: home-cpu LOAD the victims just before the probe. A home touch is documented to kill the entry, so the probe MUST read hit<=0.15 with lookup still ~1. Run with --sweep 0 first: if this does not invert, the harness cannot see an eviction at all and every 'flat' verdict is void" },
    { "victim-kill-flush", PLAT_OPT_FLAG, &g_hm_vkill_flush, "hitme-size POSITIVE CONTROL variant (implies --victim-kill): home LOAD then home CLFLUSH, so the kill leaves NO local sharer. Discriminates 'entry dead, SF-forwarded' from 'entry dead, memory-directory read': this arm MUST read hit<=0.15 AND dir>=0.80" },
    { "evict-one-node", PLAT_OPT_FLAG, &g_evict_one_node, "A/B ONLY: allocate each silent-evict buffer on a SINGLE node (the pre-2026-08-16 behaviour) instead of interleaved over every node of its socket. With SNC on this leaves half the socket's LLC slices unreachable, so victim lines survive evict_hard and the probe hits locally (~52 ns) without reaching the home CHA — measured 5/5 gate-miss vs 5/5 hit=1.000 interleaved" },
    { "no-mirror",    PLAT_OPT_FLAG, &g_hm_no_mirror, "hitme-size/ways: placeholder; the mirror topology is not implemented" },
    { "crossing-n",   PLAT_OPT_INT,  &g_hm_crossing_n,"hitme-ways: known Stage-A crossing N (0 = search the K ladder first)" },
    { "hitme-setxways", PLAT_OPT_FLAG, &g_sx,          "HitMe same (CHA,set) reduction (spec 2026-08-22): enumerate one (target_cha,target_set) bucket inside ONE 1 GiB page, ramp K, then shrink. Adds the mandatory build-window CHA witness" },
    { "target-set",   PLAT_OPT_INT,  &g_sx_set,      "hitme-setxways: PA set index to target (-1 = the 1 GiB window base's own set)" },
    { "map-in",       PLAT_OPT_STR,  &g_sx_map_in,   "hitme-setxways: an addr_map.txt with a VERIFIED set range; its delta table is cross-checked against this window's own measurement, its base_cha is NOT used" },
    { "set-bits",     PLAT_OPT_STR,  &g_sx_setbits,  "hitme-setxways: set-index bit range lo:hi when no --map-in is given. NOT verified by this run -- the wrong-set control is what carries it" },
    { "k-ladder",     PLAT_OPT_STR,  &g_sx_ladder,   "hitme-setxways: comma list of same-(CHA,set) candidate counts K" },
    { "build-cha-event", PLAT_OPT_STR, &g_sx_wit_evt,"hitme-setxways: build-window witness event, tor_ia|requests_reads" },
    { "build-cha-share-gate", PLAT_OPT_DBL, &g_sx_gate, "hitme-setxways: target_cha share of the home package the candidate build must reach" },
    { "controls",     PLAT_OPT_STR,  &g_sx_ctrls,    "hitme-setxways: comma list of same_cha_other_set|same_set_other_cha|noalloc" },
    { "setx-chunk",   PLAT_OPT_INT,  &g_sx_chunk,    "hitme-setxways: candidate store/load interleave in lines. MUST stay under the home core's per-SET private ways (L1d 12, L2 16) -- every candidate shares PA[16:6]" },
    { "setx-khammer", PLAT_OPT_INT,  &g_sx_k,        "hitme-setxways: load+clflush iterations per direct CHA probe" },
    { "setx-scan-reps", PLAT_OPT_INT, &g_sx_scan_reps,"hitme-setxways: majority-vote repetitions per direct CHA probe" },
    { "setx-rand",    PLAT_OPT_INT,  &g_sx_rand,     "hitme-setxways: random multi-bit XOR-composition checks of the measured map" },
    { "setx-nsample", PLAT_OPT_INT,  &g_sx_nsample,  "hitme-setxways: bucket lines re-probed directly for the sample_cha_gate (taken from the tail; never used as formal candidates)" },
    { "shrink-reps",  PLAT_OPT_INT,  &g_sx_shrink_reps,"hitme-setxways: repetitions per reduction test (0 = max(3, trials/3))" },
    { "no-reduce",    PLAT_OPT_FLAG, &g_sx_noreduce, "hitme-setxways: run the K ladder and the controls, skip the shrink" },
    { "witness-dir-update", PLAT_OPT_FLAG, &g_sx_wit_dirupd, "hitme-setxways: build-window witness slot 2 = DIR_UPDATE.ANY (directory writes at the target slice) instead of HITME_LOOKUP" },
    { "hitme-maskscan", PLAT_OPT_FLAG, &g_ms,        "HitMe flip-mask class scan (spec 2026-08-22-hitme-class-maskscan): which set-index bits does the eviction oracle's conflict relation actually distinguish? Reuses the setxways construction; reports APPARENT CONFLICT CLASSES, never 'HitMe sets'" },
    { "mask-k",       PLAT_OPT_INT,  &g_ms_k,        "hitme-maskscan: candidates per anchor/flip/self arm (above the setxways crossing, with margin for construction loss)" },
    { "mask-reps",    PLAT_OPT_INT,  &g_ms_reps,     "hitme-maskscan: formal repetitions per arm" },
    { "mask-screen-reps", PLAT_OPT_INT, &g_ms_sreps, "hitme-maskscan: screening repetitions (pair/random/basepoint2/self arms)" },
    { "mask-list",    PLAT_OPT_STR,  &g_ms_list,     "hitme-maskscan: comma list of set-index masks (hex or decimal) replacing the automatic single-bit set" },
    { "basepoint2-set", PLAT_OPT_INT, &g_ms_bp2,     "hitme-maskscan: the second basepoint's set index (-1 = target_set ^ 0x155)" },
    { "phases",       PLAT_OPT_STR,  &g_ms_phases,   "hitme-maskscan: which phases to run, comma list of 1..5 (phase 0 gates always run)" },
    { "mask-kladder", PLAT_OPT_STR,  &g_ms_kladder,  "hitme-maskscan: lo:hi mini K ladder, run as the H-E diagnostic on any mask whose verdict stays ambiguous (default off)" },
    { "hitme-remote-m", PLAT_OPT_FLAG, &g_rm,          "HitMe REMOTE-M construction v2 (spec 2026-08-22-hitme-remote-m-oracle): ONE remote store builds the entry, the HOME socket probes it. Runs phases 0 (go/no-go gates), 0.5 (build-witness calibration), 1 (candidate self-oracle), 2 (latency channel), 3 (capacity ladder = setxways shape), 4 (flip-mask scan = maskscan shape)" },
    { "holder-cpus",  PLAT_OPT_STR,  &g_rm_holders,  "hitme-remote-m: comma list of cpus on the FAR socket that write the candidates (default: the first 4 of that package). Every candidate shares PA[16:6], so they land in ONE L2 set per holder -- 16 ways each. Too few holders and the dirty overflow writes back, which hits the HitMe entry it just built (spec section 3.1)" },
    { "cand-sample",  PLAT_OPT_INT,  &g_rm_sample,   "hitme-remote-m P1: candidates probed per K for the allocation self-oracle (head/mid/tail). Probing is destructive, so the sampled lines are void for that trial" },
    { "alloc-ladder", PLAT_OPT_STR,  &g_rm_kalloc,   "hitme-remote-m P1: comma list of K for the allocation self-oracle" },
    { "dram-press",   PLAT_OPT_STR,  &g_rm_press,    "hitme-remote-m P2: comma list of DRAM-pressure levels (thread counts) on the home socket" },
    { "press-mb",     PLAT_OPT_INT,  &g_rm_press_mb, "hitme-remote-m P2: pressure pool MiB (must be >> the socket LLC)" },
    { "press-ms",     PLAT_OPT_INT,  &g_rm_press_ms, "hitme-remote-m P2: measured window per pressure level, ms" },
    { "wit-reps",     PLAT_OPT_INT,  &g_rm_wit_reps, "hitme-remote-m P0.5: independent builds medianed per candidate event. A one-shot calibration of a WORK-IDLE delta is not a calibration -- the first two runs disagreed by the whole range on three of the twelve candidates" },
    { "alloc-reps",   PLAT_OPT_INT,  &g_rm_alloc_reps,"hitme-remote-m P1: independent builds per (K, sample group). Each group gets its OWN build, so probing the head cannot perturb the tail" },
    { "alloc-groups", PLAT_OPT_INT,  &g_rm_groups,   "hitme-remote-m P1: sample groups spread evenly over the candidate BUILD ORDER (3 = head/mid/tail). Raise it to locate where survival stops instead of only bracketing it -- which end dies says which mechanism ate the candidates" },
    { "sc-construct", PLAT_OPT_STR, &g_sc_construct, "hitme-setcount: alloc_m_rem (default, ds v4: home store -> remote store, probed by one home load -- the remote RFO is served by a FORWARD, which is the only thing that allocates on this part) or alloc_fwd (v1: home store -> remote load -> remote evict, probed from the REMOTE core; kept only to reproduce the 2026-08-23 runs, and marked superseded in summary.md)" },
    { "rm-probe-snoop2", PLAT_OPT_FLAG, &g_rm_snpdiag2, "hitme-remote-m P0: like --rm-probe-snoop but the `dir` column is RspI (the far socket does NOT have the line) and `snoops` is RspS (it still has a clean shared copy). The two are opposite meanings that --rm-probe-snoop buckets together" },
    { "rm-probe-snoop", PLAT_OPT_FLAG, &g_rm_snpdiag, "hitme-remote-m P0: replace the probe window's DIR_LOOKUP/SNOOPS_SENT slots with SNOOP_RESP split by class -- the `dir` column becomes FORWARD-class responses (the far socket still had the line) and `snoops` becomes no-data responses (RspI/RspS: it did not). The only way to tell a live holder from a stale entry; latency cannot. Gate verdicts are meaningless in this mode -- it is a diagnostic pass" },
    { "rm-phases",    PLAT_OPT_STR,  &g_rm_phases,   "hitme-remote-m: comma list of phases to run (0,0.5,1,2,3,4). P0 always runs -- it is the go/no-go. P2 is left out of the default because its pressure threads pollute any CHA window (spec section 9.3); run it alone" },
    { "hitme-setcount", PLAT_OPT_FLAG, &g_sc,          "HitMe SET COUNT (spec 2026-08-22-hitme-set-count): how many apparent conflict classes does one CHA hold? Phase A scans PA[29:17] with flip/self arms, phase B fills EVERY other PA[16:6] set at once to exhaust the aliasing the 82-mask maskscan could not, phase C crosses 1 GiB windows for PA[30+]. Reports apparent_classes_per_cha, never 'HitMe sets'" },
    { "sc-phases",    PLAT_OPT_STR,  &g_sc_phases,   "hitme-setcount: comma list of phases (A,B,C,D). The per-target gates and the anchor arm always run" },
    { "sc-hibits",    PLAT_OPT_STR,  &g_sc_hibits,   "hitme-setcount phase A: the hi-bit range lo-hi to scan, inside 17..29 (below 17 is the set index itself, above 29 is outside a 1 GiB window and belongs to phase C)" },
    { "sc-k",         PLAT_OPT_INT,  &g_sc_k,        "hitme-setcount: candidates per flip/self arm in phases A and C. Must sit above the setxways cliff with margin" },
    { "sc-rand-ladder", PLAT_OPT_STR, &g_sc_randlad, "hitme-setcount: integer K ladder for the A0 safety net and the C2 pool ladder, drawn RANDOMLY from the bucket instead of as an ascending PA prefix" },
    { "sc-fill-k",    PLAT_OPT_INT,  &g_sc_fill_k,   "hitme-setcount phase B: candidates built in EVERY non-victim set. NO DEFAULT -- it is the setxways cliff, and writing a measured result into this binary would hide it (spec section 9.3)" },
    { "sc-fill-chunk", PLAT_OPT_INT, &g_sc_fill_chunk,"hitme-setcount phase B: build chunk for the cross-set fill. Safe at 2048 because the fill is set-major rotated (one line per set per chunk); the victim's OWN set is still built at --setx-chunk" },
    { "sc-fill-ladder", PLAT_OPT_STR, &g_sc_fillladder,"hitme-setcount phase B: optional S' ladder, comma list of POWERS OF TWO set-group sizes. It is B2's dry run and also the build-duration ladder (spec section 10)" },
    { "sc-sample",    PLAT_OPT_INT,  &g_sc_sample,   "hitme-setcount B3: candidates probed for the allocation self-oracle, spread over the build order. Probing is destructive, so each group gets its own rebuild" },
    { "sc-groups",    PLAT_OPT_INT,  &g_sc_groups,   "hitme-setcount B3: sample groups over the build order (each is rebuilt independently)" },
    { "sc-windows",   PLAT_OPT_INT,  &g_sc_windows,  "hitme-setcount C1: EXTRA 1 GiB hugepages to open beside the victim's window. Each is calibrated with its own base_cha probe; a 2 MiB fallback is NOT allowed (spec section 9.4)" },
    { "sc-2m-pool",   PLAT_OPT_INT,  &g_sc_pool2m,   "hitme-setcount C2: 2 MiB pool pages. Each contributes exactly ONE candidate for the target (CHA,set) and its PA[63:21] is whatever the kernel handed out, i.e. a random multi-bit mask over PA[30+]" },
    { "sc-reps",      PLAT_OPT_INT,  &g_sc_reps,     "hitme-setcount: formal repetitions per arm" },
    { "sc-screen-reps", PLAT_OPT_INT, &g_sc_sreps,   "hitme-setcount: screening repetitions (second basepoint, controls, B3, the S' ladder)" },
    { "sc-fill-groups", PLAT_OPT_INT, &g_sc_fill_groups, "hitme-setcount phase B: sweep the non-victim sets as N DISJOINT groups (N a power of two, selected by the low set-index bits) instead of filling all 2047 at once. 1 = the spec's one-shot fill. Raise it when the one-shot fill overruns the structure's allocation (B3 alive_rate < 0.9): every mask is still covered, just not simultaneously" },
    { "sc-cliff",     PLAT_OPT_INT,  &g_sc_cliff,    "hitme-setcount phase B: the setxways cliff, used for the OWN-set depths (fill_all_lo = cliff-1, fill_all_hi = cliff+2). 0 = use --sc-fill-k, which is the spec's coupling. Decouple them when the fill has to run deeper than the cliff to land cliff-many LIVE entries per set: allocation is probabilistic (a remote request served from memory allocates nothing), so fill_k x alive_rate, not fill_k, is what a set actually presents to the victim" },
    { "sc-reset-scope", PLAT_OPT_STR, &g_sc_rscope,  "hitme-setcount phase B: 'arm' (default) resets only the lines the current arm rebuilds every trial and replays the full registry once at each arm boundary; 'trial' is the spec's per-trial full reset. At phase B's scale the full reset is 50-82k home loads+CLFLUSHes on the target slice per trial, and it SUPPRESSES the allocation being measured -- the no-fill positive control falls 86.7% -> 48.4% -> 6.5% as it grows (see sc_arm_scope())" },
    { "sc-targets",   PLAT_OPT_STR,  &g_sc_targets,  "hitme-setcount phase D: extra targets as cha:set,cha:set. Phase D on node 1 needs a separate process (--node 1) -- read hdm_db_nc_host_reset.md first" },
    { NULL, 0, NULL, NULL },
};

/* Host-only: needs root + MSR for the CHA PMON; no BAR. unfreeze_pmon=1 clears
 * a stale global freeze and records it in the manifest. */
static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1,
                                    .unfreeze_pmon = 1 };

static void accum(tot_t tot, const plat_cha_snap_t *a, const plat_cha_snap_t *b)
{
    plat_cha_delta_t d;
    plat_cha_delta(a, b, &d);      /* masks to 48 bits, clamps a backwards read */
    for (int k = 0; k < g_nsock; k++)
        for (int i = 0; i < PLAT_CHA_MAX; i++)
            for (int e = 0; e < NUM_SLOTS; e++)
                tot[k][i][e] += plat_cha_at(&d, k, i, e);
}
static uint64_t home_sum(const tot_t tot, int e)
{
    int64_t s = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++)   /* inactive slices contribute 0 */
        s += tot[g_home_pkg][i][e];
    return (uint64_t)s;
}

/* ================= HOME MEMORY-PATH counters (M2M PCICFG + iMC perf) =======
 * Step-1 asks whether a HitMe hit changes what the home's memory path DOES,
 * not just how long the CHA holds the request. Two questions, two instruments:
 *
 *   (a) "does the hit make the home read DRAM twice?"  -> M2M IMC_READS (0x24)
 *       + iMC CAS_COUNT.RD. The CAS law (cas_rd == m2m_rd + m2m_wr, underfill
 *       0/300 corners in the cacheline_state_lat sweeps) says no M2M-issued
 *       read is ever dropped before the DRAM, so an extra trip MUST show as
 *       an extra count on both.
 *   (b) "does the hit SUPPRESS the speculative read instead?" -> the M2M
 *       prefetch CAM, which is where a speculative memory read lives before
 *       it commits: PREFCAM_INSERTS (0x56) = speculative reads inserted,
 *       PREFCAM_DEMAND_DROPS (0x58) = speculative reads dropped. This is the
 *       counter UPSTREAM of the DRAM that event_07/08/09 §0 called the blind
 *       spot; it is not blind, it was simply never read on this pair.
 *       umask CH0_XPT|CH0_UPI|CH1_XPT|CH1_UPI = 0x0F (XPT = local/core-side
 *       speculation, UPI = remote-request speculation; our timed op is a
 *       REMOTE read, so the UPI half is the one that should move).
 *
 * Pass B adds the return path: DIRECT2UPI_NOT_TAKEN_DIRSTATE (0x1A) and
 * DIRECT2UPI_TXN_OVERRIDE (0x1C) — SPR has NO "D2UPI taken" event (uncore
 * PMON guide Table 2-235 sheet 2, p212: only the two NOT_TAKEN flavours and
 * the TXN_OVERRIDE count), so "did the fast M2M->UPI return get refused" has
 * to be read off the negative events. Plus IMC_WRITES + M2M DIRECTORY_UPDATE
 * for the dir write-amplification side.
 *
 * Both instruments are gated by the SAME global freeze MSR 0x2ff0 the CHA
 * shutter drives, so arming once per pass and diffing raw counters at the
 * plat_cha_shutter open/close points inherits the WORK/IDLE windowing exactly.
 * Counters are read HOME-SOCKET only (the lines are NUMA-bound there). */
#define M2M_PER_SOCK    4
#define M2M_DID         0x324a
#define M2M_BOX_CTL     0x438
#define M2M_CTR0        0x440      /* CTR0..3 at +8n, 48-bit            */
#define M2M_CTL0        0x468      /* CTL0..3 at +8n; xtra in high dword */
#define M2M_BOXCTL_RST  ((uint32_t)((1u<<9)|(1u<<8)))   /* rst ctrs + ctrl (WO) */
#define M2M_BOXCTL_THAW 0u                              /* frz=bit0 clear       */

static int g_m2m_fd[MAX_SOCKETS][M2M_PER_SOCK];
static int g_m2m_n[MAX_SOCKETS];

static void m2m_open_all(void)
{
    for (int s = 0; s < MAX_SOCKETS; s++) {
        g_m2m_n[s] = 0;
        for (int i = 0; i < M2M_PER_SOCK; i++) g_m2m_fd[s][i] = -1;
    }
    DIR *d = opendir("/sys/bus/pci/devices");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[300]; unsigned vend = 0, did = 0; int node = -1; FILE *f;
        snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/vendor", de->d_name);
        if ((f = fopen(path, "r"))) { if (fscanf(f, "%x", &vend) != 1) vend = 0; fclose(f); }
        snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/device", de->d_name);
        if ((f = fopen(path, "r"))) { if (fscanf(f, "%x", &did) != 1) did = 0; fclose(f); }
        if (vend != 0x8086 || did != M2M_DID) continue;
        snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/numa_node", de->d_name);
        if ((f = fopen(path, "r"))) { if (fscanf(f, "%d", &node) != 1) node = -1; fclose(f); }
        if (node < 0 || node >= MAX_SOCKETS || g_m2m_n[node] >= M2M_PER_SOCK) continue;
        snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/config", de->d_name);
        int fd = open(path, O_RDWR);
        if (fd >= 0) g_m2m_fd[node][g_m2m_n[node]++] = fd;
    }
    closedir(d);
    fprintf(stderr, "[m2m] boxes: S0=%d S1=%d%s\n", g_m2m_n[0], g_m2m_n[1],
            (g_m2m_n[0] == M2M_PER_SOCK && g_m2m_n[1] == M2M_PER_SOCK)
              ? "" : " (INCOMPLETE — mem-path figures degraded)");
}
static void m2m_w32(int fd, off_t off, uint32_t v)
{ if (pwrite(fd, &v, 4, off) != 4) { /* best effort */ } }

/* program all 4 slots on every box of the home socket; call while FROZEN */
static void m2m_arm(const m2m_slot_t *sl)
{
    for (int i = 0; i < g_m2m_n[g_home_pkg]; i++) {
        int fd = g_m2m_fd[g_home_pkg][i];
        m2m_w32(fd, M2M_BOX_CTL, M2M_BOXCTL_RST);
        for (int e = 0; e < NUM_SLOTS; e++) {
            m2m_w32(fd, M2M_CTL0 + 8 * e,
                    (uint32_t)sl[e].ev
                  | ((uint32_t)sl[e].um << PMON_CTL_UMASK_SHIFT));
            m2m_w32(fd, M2M_CTL0 + 8 * e + 4, sl[e].xtra);
        }
        m2m_w32(fd, M2M_BOX_CTL, M2M_BOXCTL_THAW);
    }
}
static void m2m_snap(uint64_t out[NUM_SLOTS])
{
    for (int e = 0; e < NUM_SLOTS; e++) {
        uint64_t sum = 0;
        for (int i = 0; i < g_m2m_n[g_home_pkg]; i++) {
            uint64_t v = 0;
            if (pread(g_m2m_fd[g_home_pkg][i], &v, 8, M2M_CTR0 + 8 * e) == 8)
                sum += v & ((1ULL << 48) - 1);
        }
        out[e] = sum;
    }
}

/* ---- iMC CAS_COUNT via perf_event_open (MMIO box: no PCICFG/MSR path) ----
 * RD 0xcf = all reads incl. underfill, WR 0xf0 = all writes. Same global
 * freeze gating, so a base read at window start + a read at window end
 * bracket exactly the unfrozen traffic. */
#define IMC_MAX_FD 16
#define IMC_NEV    2
static const uint64_t IMC_UM[IMC_NEV] = { 0xcf, 0xf0 };
static const char    *IMC_NM[IMC_NEV] = { "cas_rd", "cas_wr" };
static int      g_imcfd[MAX_SOCKETS][IMC_NEV][IMC_MAX_FD];
static int      g_imcfd_n[MAX_SOCKETS];

static void imc_open_all(void)
{
    g_imcfd_n[0] = g_imcfd_n[1] = 0;
    for (int b = 0; b < IMC_MAX_FD; b++) {
        char path[128]; FILE *f;
        snprintf(path, sizeof path,
                 "/sys/bus/event_source/devices/uncore_imc_%d/type", b);
        if (!(f = fopen(path, "r"))) break;            /* boxes are contiguous */
        int type = 0; if (fscanf(f, "%d", &type) != 1) type = 0; fclose(f);
        if (!type) continue;
        int cpus[MAX_SOCKETS] = { 0, 32 };
        snprintf(path, sizeof path,
                 "/sys/bus/event_source/devices/uncore_imc_%d/cpumask", b);
        if ((f = fopen(path, "r"))) {
            if (fscanf(f, "%d,%d", &cpus[0], &cpus[1]) != 2) { cpus[0] = 0; cpus[1] = 32; }
            fclose(f);
        }
        for (int k = 0; k < MAX_SOCKETS; k++) {
            int s = plat_cpu_pkg(cpus[k]);
            if (s < 0 || s >= MAX_SOCKETS || g_imcfd_n[s] >= IMC_MAX_FD) continue;
            int got = 0;
            for (int e = 0; e < IMC_NEV; e++) {
                struct perf_event_attr at; memset(&at, 0, sizeof at);
                at.type = (uint32_t)type; at.size = sizeof at;
                at.config = 0x05ULL | (IMC_UM[e] << 8);
                long fd = syscall(SYS_perf_event_open, &at, -1, cpus[k], -1, 0);
                g_imcfd[s][e][g_imcfd_n[s]] = (fd >= 0) ? (int)fd : -1;
                if (fd >= 0) got++;
            }
            if (got) g_imcfd_n[s]++;
        }
    }
    fprintf(stderr, "[imc] perf CAS boxes (rd/wr each): S0=%d S1=%d%s\n",
            g_imcfd_n[0], g_imcfd_n[1],
            (g_imcfd_n[0] && g_imcfd_n[1]) ? "" : " (MISSING — cas_* degraded)");
}
static void imc_snap(uint64_t out[IMC_NEV])
{
    for (int e = 0; e < IMC_NEV; e++) {
        uint64_t sum = 0;
        for (int i = 0; i < g_imcfd_n[g_home_pkg]; i++) {
            uint64_t v = 0; int fd = g_imcfd[g_home_pkg][e][i];
            if (fd >= 0 && read(fd, &v, sizeof v) == (ssize_t)sizeof v) sum += v;
        }
        out[e] = sum;
    }
}
/* 48-bit-safe delta with the same runaway clamp the CHA path uses */
static uint64_t dmem(uint64_t b, uint64_t a)
{ uint64_t d = (b - a) & 0xFFFFFFFFFFFFULL; return (d >> 40) ? 0 : d; }

/* ---- evict_hard: displace this cpu's lines from L1/L2 AND the LLC ----
 * host_evict_self's single sequential pass does not work here: the SPR LLC's
 * adaptive (DRRIP-class) replacement classifies a pure stream as no-reuse and
 * inserts it at distant re-reference, so resident lines survive and the
 * "evicted" target still hits in the local LLC (~50 ns, first smoke run).
 * Defeat it by LOOKING reusable: sweep 8 MiB chunks THREE times each (the
 * re-touches promote the evictor's lines, forcing real victims), with a
 * prime-strided visit order inside the chunk so no prefetch/stream detector
 * classifies it. The target lines get no hits during this, so they age out.
 * A clean victim still leaves SILENTLY — the property the arms rely on. */
static uint64_t g_evict_sink;
static void evict_hard(void *buf, size_t bytes)
{
    const size_t CHUNK = 8u << 20, N = CHUNK / LINE_SIZE;   /* 131072 lines */
    const size_t STRIDE = 131071;                           /* prime, ~N */
    uint64_t sink = 0;
    for (size_t base = 0; base + CHUNK <= bytes; base += CHUNK) {
        const volatile uint8_t *b = (const volatile uint8_t *)buf + base;
        for (int rep = 0; rep < 3; rep++)
            for (size_t i = 0; i < N; i++)
                sink += *(const volatile uint64_t *)
                        (b + ((i * STRIDE) % N) * LINE_SIZE);
    }
    _mm_mfence();
    g_evict_sink += sink;
}

/* ---- matched-duration idle spin (WORK-IDLE ambient subtraction) ---- */
static void spin_tsc(uint64_t ticks)
{
    uint64_t t0 = __rdtsc();
    while (__rdtsc() - t0 < ticks) _mm_pause();
}

/* ---- build-step executor ---- */
static void exec_step(step_t st, char *lb, unsigned nlines, unsigned rd,
                      char *thr, unsigned tlines)
{
    host_op_result_t r;
    switch (st) {
    case ST_PFW_REQ:
        plat_cpu_pin(g_req_cpu);
        for (unsigned L = 0; L < nlines; L++)
            host_prefetchw((volatile uint64_t *)line_at(lb, L), &r);
        break;
    case ST_LOAD_REQ:
        plat_cpu_pin(g_req_cpu);
        for (unsigned L = 0; L < nlines; L++)
            host_load_cacheable((volatile uint64_t *)line_at(lb, L), &r);
        break;
    case ST_STORE_REQ:
        plat_cpu_pin(g_req_cpu);
        for (unsigned L = 0; L < nlines; L++)
            host_store_cacheable((volatile uint64_t *)line_at(lb, L),
                                 (uint64_t)rd << 32 | (L + 1), &r);
        break;
    case ST_LOAD_HOME:
        plat_cpu_pin(g_home_cpu);
        for (unsigned L = 0; L < nlines; L++)
            host_load_cacheable((volatile uint64_t *)line_at(lb, L), &r);
        break;
    case ST_STORE_HOME:
        plat_cpu_pin(g_home_cpu);
        for (unsigned L = 0; L < nlines; L++)
            host_store_cacheable((volatile uint64_t *)line_at(lb, L),
                                 (uint64_t)rd << 32 | (L + 1), &r);
        break;
    case ST_EVICT_REQ:
        plat_cpu_pin(g_req_cpu);
        evict_hard(g_evict_buf[plat_cpu_pkg(g_req_cpu)], g_evict_bytes);
        break;
    case ST_EVICT_HOME:
        plat_cpu_pin(g_home_cpu);
        evict_hard(g_evict_buf[g_home_pkg], g_evict_bytes);
        break;
    case ST_THRASH_REQ:
        plat_cpu_pin(g_req_cpu);
        for (unsigned t = 0; t < tlines; t++)
            host_prefetchw((volatile uint64_t *)(thr + (size_t)t * LINE_SIZE), &r);
        break;
    case ST_FLUSH_HOME:
        /* home-side clflush: writes the M copy back and drops every cached
         * copy WITHOUT creating a HitMe entry (local request; no entry
         * exists yet in the arms that use this). Lets a cold arm share the
         * warm arm's dir-normalizing STORE_HOME prefix. */
        plat_cpu_pin(g_home_cpu);
        for (unsigned L = 0; L < nlines; L++)
            _mm_clflush((void *)line_at(lb, L));
        break;
    case ST_END: break;
    }
    _mm_mfence();
}

/* ---- one (arm, pass) run over fresh slices ----
 * Counts the WORK window (timed sweep in T/C, the build in B) and a matched-
 * duration IDLE window right after it on the same cpu; reports WORK, IDLE and
 * NET = WORK - IDLE per op. rate_out (pass T only) gets the home NET rates. */
static void run_arm_pass(const arm_t *A, int pass, const slot_t *slots,
                         char *lines_base, char *thr_base,
                         unsigned nlines, unsigned rounds, unsigned tlines,
                         uint64_t *ticks, double rate_out[NUM_SLOTS])
{
    plat_cha_program(g_cha, slots, NUM_SLOTS);

    long long pf_orig = plat_cpu_prefetch_disable(g_req_cpu);
    unsigned step = (nlines * 5) / 8 | 1, fired = 0;
    host_op_result_t r;
    tot_t tot_w; memset(tot_w, 0, sizeof(tot_w));
    tot_t tot_i; memset(tot_i, 0, sizeof(tot_i));
    plat_cha_snap_t sa, sb;

    for (unsigned rd = 0; rd < rounds; rd++) {
        /* virgin slice per (arm, pass, round); one target line per page */
        char *lb  = lines_base + ((size_t)pass * rounds + rd) * nlines * PAGE_SIZE;
        char *thr = A->uses_thrash
                  ? thr_base + ((size_t)pass * rounds + rd) * tlines * LINE_SIZE : NULL;
        uint64_t w0, w_ticks;

        /* ---- build (the counted window in pass B) ---- */
        if (pass == PASS_B) {
            /* pre-warm TLB/PTE on BOTH build cpus (shutter closed) so the
             * counted build window carries no page-walk traffic */
            plat_cpu_pin(g_home_cpu);
            for (unsigned L = 0; L < nlines; L++)
                host_load_cacheable((volatile uint64_t *)prewalk_at(lb, L), &r);
            plat_cpu_pin(g_req_cpu);
            for (unsigned L = 0; L < nlines; L++)
                host_load_cacheable((volatile uint64_t *)prewalk_at(lb, L), &r);
            plat_cha_snap(g_cha, &sa); plat_cha_shutter(g_cha, 0);
        }
        w0 = __rdtsc();
        for (int st = 0; st < MAX_STEPS && A->build[st] != ST_END; st++)
            exec_step(A->build[st], lb, nlines, rd, thr, tlines);
        w_ticks = __rdtsc() - w0;
        if (pass == PASS_B) {
            plat_cha_shutter(g_cha, 1); plat_cha_snap(g_cha, &sb); accum(tot_w, &sa, &sb);
            /* matched idle window, same cpu the build ended on */
            plat_cha_snap(g_cha, &sa); plat_cha_shutter(g_cha, 0); spin_tsc(w_ticks);
            plat_cha_shutter(g_cha, 1);
            plat_cha_snap(g_cha, &sb); accum(tot_i, &sa, &sb);
        }

        /* ---- timed sweep (counted in T/C) ---- */
        plat_cpu_pin(A->timed_home ? g_home_cpu : g_req_cpu);
        /* re-warm TLB/PTE AFTER the build: an evict step flushes the PTE
         * lines and the TLB, and a cold walk inside the counted window would
         * add a remote PTE read (+1 home lookup) in front of every timed op */
        for (unsigned L = 0; L < nlines; L++)
            host_load_cacheable((volatile uint64_t *)prewalk_at(lb, L), &r);
        (void)plat_cpu_ramp();          /* ramp the req core (frozen, uncounted) */
        if (pass != PASS_B) { plat_cha_snap(g_cha, &sa); plat_cha_shutter(g_cha, 0); }
        w0 = __rdtsc();
        for (unsigned i = 0; i < nlines; i++) {
            unsigned idx = (unsigned)(((uint64_t)i * step) % nlines);
            volatile uint64_t *p = (volatile uint64_t *)line_at(lb, idx);
            if (A->timed_is_store)
                host_store_cacheable(p, ((uint64_t)rd << 32) | (idx + 1), &r);
            else
                host_load_cacheable(p, &r);
            ticks[fired++] = r.latency_ticks;
        }
        w_ticks = __rdtsc() - w0;
        if (pass != PASS_B) {
            plat_cha_shutter(g_cha, 1); plat_cha_snap(g_cha, &sb); accum(tot_w, &sa, &sb);
            plat_cha_snap(g_cha, &sa); plat_cha_shutter(g_cha, 0); spin_tsc(w_ticks);
            plat_cha_shutter(g_cha, 1);
            plat_cha_snap(g_cha, &sb); accum(tot_i, &sa, &sb);
        }
    }
    plat_cpu_prefetch_restore(g_req_cpu, pf_orig);

    /* ---- report home-socket work/idle/net per op ---- */
    unsigned ops = fired ? fired : 1;
    plat_report_say(g_rep, "  pass %s (home S%d, per op)\n", PASS_DESC[pass], g_home_pkg);
    plat_report_say(g_rep, "    %-6s", "");
    for (int e = 0; e < NUM_SLOTS; e++) plat_report_say(g_rep, "  %-13s", slots[e].name);
    plat_report_say(g_rep, "\n");
    double net[NUM_SLOTS];
    for (int e = 0; e < NUM_SLOTS; e++)
        net[e] = ((double)home_sum(tot_w, e) - (double)home_sum(tot_i, e)) / ops;
    plat_report_say(g_rep, "    work  ");
    for (int e = 0; e < NUM_SLOTS; e++)
        plat_report_say(g_rep, "  %-13.3f", (double)home_sum(tot_w, e) / ops);
    plat_report_say(g_rep, "\n    idle  ");
    for (int e = 0; e < NUM_SLOTS; e++)
        plat_report_say(g_rep, "  %-13.3f", (double)home_sum(tot_i, e) / ops);
    plat_report_say(g_rep, "\n    NET   ");
    for (int e = 0; e < NUM_SLOTS; e++) plat_report_say(g_rep, "  %-13.3f", net[e]);
    plat_report_say(g_rep, "\n");
    if (rate_out) for (int e = 0; e < NUM_SLOTS; e++) rate_out[e] = net[e];

    if (pass == PASS_T) {
        plat_dist_t dist; plat_dist_u64(ticks, fired, &dist);
        plat_report_say(g_rep, "    timed %s: ops=%u  median=%lu ns  [p25=%lu, p75=%lu]\n",
               A->timed_is_store ? "STORE" : "LOAD", fired,
               (unsigned long)host_tsc_to_ns((uint64_t)dist.p50),
               (unsigned long)host_tsc_to_ns((uint64_t)dist.p25),
               (unsigned long)host_tsc_to_ns((uint64_t)dist.p75));
    }
}

/* ---- STEP 1: the §5 promotion cut ----
 * Interleaves the PROVEN warm/cold pair (warm_e_fwd / cold_e) inside every
 * round — the step-0 runs showed cold_e's TSC median wandering 181..231 ns
 * ACROSS runs while warm stayed put, so only a same-run, order-alternated
 * comparison is trustworthy. Per (pass, round): build warm, time it, build
 * cold, time it (order flipped on odd rounds), counters accumulated per arm,
 * matched idle windows subtracted. Residency frame: R_ns = (occ/ins) /
 * uncore_GHz with the uncore clock SELF-CALIBRATED from CLOCKTICKS vs the
 * TSC wall time of the same windows (DVFS-proof; the event-11 lesson — do
 * not cross-compare this frame with TSC legs). */
static void run_step1(const arm_t *warm, const arm_t *cold,
                      const slot_t *const slot_tab[S1_NUM_PASSES],
                      const char *const desc_tab[S1_NUM_PASSES],
                      const char *gate_name,
                      char *lines, unsigned nlines, unsigned rounds)
{
    const arm_t *arms[2] = { warm, cold };
    const char  *tag[2]  = { "warm", "cold" };
    int tcpu = warm->timed_home ? g_home_cpu : g_req_cpu;
    host_op_result_t r;
    uint64_t *tk[2];
    tk[0] = malloc((size_t)nlines * rounds * sizeof(uint64_t));
    tk[1] = malloc((size_t)nlines * rounds * sizeof(uint64_t));

    plat_report_say(g_rep, "\n==== STEP 1: interleaved %s(warm) vs %s(cold) — TOR residency cut"
           " (timed on %s cpu%d) ====\n",
           warm->name, cold->name, warm->timed_home ? "HOME" : "REQ", tcpu);

    for (int pass = 0; pass < S1_NUM_PASSES; pass++) {
        plat_cha_program(g_cha, slot_tab[pass], NUM_SLOTS);
        const m2m_slot_t *msl = S1_M2M[pass];
        if (msl) m2m_arm(msl);              /* armed while globally frozen */
        int ah = plat_cha_nactive(g_cha, g_home_pkg);

        long long pf_orig = plat_cpu_prefetch_disable(tcpu);
        unsigned step = (nlines * 5) / 8 | 1;
        static tot_t tw[2];
        static tot_t ti[2];
        memset(tw, 0, sizeof(tw)); memset(ti, 0, sizeof(ti));
        /* memory-path accumulators: [arm][slot] M2M, [arm][ev] iMC CAS */
        uint64_t mw[2][NUM_SLOTS] = {{0}}, mi[2][NUM_SLOTS] = {{0}};
        uint64_t cw[2][IMC_NEV]   = {{0}}, ci[2][IMC_NEV]   = {{0}};
        uint64_t ma[NUM_SLOTS], mb[NUM_SLOTS], ca[IMC_NEV], cb[IMC_NEV];
        double   wall_ns[2] = { 0, 0 };
        unsigned fired[2]   = { 0, 0 };
        plat_cha_snap_t sa, sb;

        for (unsigned rd = 0; rd < rounds; rd++) {
            for (int k = 0; k < 2; k++) {
                int a = (rd & 1) ? 1 - k : k;        /* alternate arm order */
                const arm_t *A = arms[a];
                char *lb = lines + ((size_t)a * S1_NUM_PASSES * rounds
                                  + (size_t)pass * rounds + rd) * nlines * PAGE_SIZE;
                /* build (uncounted; both arms are thrash-free) */
                for (int st = 0; st < MAX_STEPS && A->build[st] != ST_END; st++)
                    exec_step(A->build[st], lb, nlines, rd, NULL, 0);
                /* prewalk + ramp on the timed cpu */
                plat_cpu_pin(tcpu);
                for (unsigned L = 0; L < nlines; L++)
                    host_load_cacheable((volatile uint64_t *)prewalk_at(lb, L), &r);
                (void)plat_cpu_ramp();
                /* counted timed sweep */
                plat_cha_snap(g_cha, &sa); if (msl) { m2m_snap(ma); imc_snap(ca); }
                plat_cha_shutter(g_cha, 0);
                uint64_t w0 = __rdtsc();
                for (unsigned i = 0; i < nlines; i++) {
                    unsigned idx = (unsigned)(((uint64_t)i * step) % nlines);
                    host_load_cacheable((volatile uint64_t *)line_at(lb, idx), &r);
                    tk[a][fired[a]++] = r.latency_ticks;
                }
                uint64_t w_ticks = __rdtsc() - w0;
                plat_cha_shutter(g_cha, 1); plat_cha_snap(g_cha, &sb); accum(tw[a], &sa, &sb);
                if (msl) {
                    m2m_snap(mb); imc_snap(cb);
                    for (int e = 0; e < NUM_SLOTS; e++) mw[a][e] += dmem(mb[e], ma[e]);
                    for (int e = 0; e < IMC_NEV;   e++) cw[a][e] += dmem(cb[e], ca[e]);
                }
                wall_ns[a] += (double)host_tsc_to_ns(w_ticks);
                /* matched idle window */
                plat_cha_snap(g_cha, &sa); if (msl) { m2m_snap(ma); imc_snap(ca); }
                plat_cha_shutter(g_cha, 0); spin_tsc(w_ticks); plat_cha_shutter(g_cha, 1);
                plat_cha_snap(g_cha, &sb); accum(ti[a], &sa, &sb);
                if (msl) {
                    m2m_snap(mb); imc_snap(cb);
                    for (int e = 0; e < NUM_SLOTS; e++) mi[a][e] += dmem(mb[e], ma[e]);
                    for (int e = 0; e < IMC_NEV;   e++) ci[a][e] += dmem(cb[e], ca[e]);
                }
            }
        }
        plat_cpu_prefetch_restore(tcpu, pf_orig);

        /* ---- report ---- */
        plat_report_say(g_rep, "\n  pass %s (home S%d, %d CHAs%s)\n", desc_tab[pass],
               g_home_pkg, ah,
               msl ? (g_m2m_n[g_home_pkg] == M2M_PER_SOCK
                        ? ", 4 M2M boxes" : ", M2M INCOMPLETE") : "");
        double res_ns[2] = { 0, 0 }; uint64_t med[2] = { 0, 0 };
        double mnet[2][NUM_SLOTS], cnet[2][IMC_NEV];
        for (int a = 0; a < 2; a++) {
            unsigned ops = fired[a] ? fired[a] : 1;
            double net[NUM_SLOTS];
            for (int e = 0; e < NUM_SLOTS; e++)
                net[e] = ((double)home_sum(tw[a], e)
                        - (double)home_sum(ti[a], e)) / ops;
            for (int e = 0; e < NUM_SLOTS; e++)
                mnet[a][e] = ((double)mw[a][e] - (double)mi[a][e]) / ops;
            for (int e = 0; e < IMC_NEV; e++)
                cnet[a][e] = ((double)cw[a][e] - (double)ci[a][e]) / ops;
            plat_dist_t dist; plat_dist_u64(tk[a], fired[a], &dist);
            med[a] = host_tsc_to_ns((uint64_t)dist.p50);
            if (msl) {
                plat_report_say(g_rep, "    %s ", tag[a]);
                for (int e = 0; e < NUM_SLOTS; e++)
                    plat_report_say(g_rep, " %s/op=%+7.3f", msl[e].name, mnet[a][e]);
                for (int e = 0; e < IMC_NEV; e++)
                    plat_report_say(g_rep, " %s/op=%+7.3f", IMC_NM[e], cnet[a][e]);
                if (pass == S1P_MEMC) {
                    plat_report_say(g_rep, "  |");
                    for (int e = 0; e < NUM_SLOTS; e++)
                        plat_report_say(g_rep, " %s/op=%6.3f",
                                        slot_tab[pass][e].name, net[e]);
                    plat_report_say(g_rep, "  tsc_med=%lu ns\n", (unsigned long)med[a]);
                } else
                plat_report_say(g_rep, "  |%s/op=%6.3f  tsc_med=%lu ns\n",
                       slot_tab[pass][NUM_SLOTS - 1].name, net[NUM_SLOTS - 1],
                       (unsigned long)med[a]);
            } else if (pass != S1P_EQV) {
                /* self-calibrated uncore clock: work-window CLOCKTICKS per
                 * CHA over the same windows' TSC wall time */
                double clk = (double)home_sum(tw[a], 2) / (ah ? ah : 1);
                double ghz = wall_ns[a] > 0 ? clk / wall_ns[a] : 0;
                res_ns[a]  = (net[1] > 0.01 && ghz > 0)
                           ? net[0] / net[1] / ghz : 0;
                plat_report_say(g_rep, "    %s  ins/op=%6.3f  occ/op=%9.1f  R_home=%6.1f ns"
                       "  %s/op=%6.3f  uncore=%.2f GHz  tsc_med=%lu ns\n",
                       tag[a], net[1], net[0], res_ns[a], gate_name, net[3],
                       ghz, (unsigned long)med[a]);
            } else {
                plat_report_say(g_rep, "    %s ", tag[a]);
                for (int e = 0; e < NUM_SLOTS; e++)
                    plat_report_say(g_rep, " %s/op=%6.3f", slot_tab[pass][e].name, net[e]);
                plat_report_say(g_rep, "  tsc_med=%lu ns\n", (unsigned long)med[a]);
            }
        }
        if (msl) {
            /* warm−cold: >0 means the HitMe HIT arm did MORE of it.
             * The version-A prediction (hit re-reads DRAM) is Δimc_rd ~ +1. */
            plat_report_say(g_rep, "    ==> Δ(warm−cold) ");
            for (int e = 0; e < NUM_SLOTS; e++)
                plat_report_say(g_rep, " %s=%+.3f", msl[e].name, mnet[0][e] - mnet[1][e]);
            for (int e = 0; e < IMC_NEV; e++)
                plat_report_say(g_rep, " %s=%+.3f", IMC_NM[e], cnet[0][e] - cnet[1][e]);
            plat_report_say(g_rep, "   ΔTSC=%+ld ns\n", (long)med[0] - (long)med[1]);
        } else if (pass != S1P_EQV && res_ns[0] > 0 && res_ns[1] > 0)
            plat_report_say(g_rep, "    ==> ΔR_home (cold−warm) = %+.1f ns   ΔTSC = %+ld ns\n",
                   res_ns[1] - res_ns[0], (long)med[1] - (long)med[0]);
        fflush(stdout);
    }
    free(tk[0]); free(tk[1]);
}

/* ================= --pmon-smoke: HitMe PMON-oracle smoke ====================
 * Spec: doc/specs/done/2026-08-16-hitme-pmon-smoke-ds.zh.md. Before any HitMe
 * capacity/ways probe, prove the PMON oracle is a stable discriminator:
 *   A warm remote read:  HITME_HIT ~= 1/op,  DIR_LOOKUP ~= 0/op
 *   B cold remote read:  HITME_HIT ~= 0/op,  DIR_LOOKUP ~= 1/op
 *   C local dir-gating warm: DIR_LOOKUP / M2M IMC_READS / M2M DIRECTORY_LOOKUP
 *                            ~= 0/op
 *   D local dir-gating cold: the same three counters ~= 1/op
 * HITME_MISS / HITME_UPDATE / CHA IMC_READS_COUNT are NOT used (dead on this
 * part); miss is DERIVED. Latency is recorded, never a verdict: OSB broadcasts
 * the snoop in parallel with the directory read, so a proven dir-gating delta
 * often shows 0 ns. If A-D pass, the §6 mini pressure ladder runs — it is a
 * gate ("can candidates displace victims at all"), not a capacity measurement.
 */

enum { SM_P_CHA = 0, SM_P_EQ, SM_P_MEM, SM_N_PASSES };

/* §4.1 CHA pass: hit oracle + dir fallback oracle + window sanity. */
static const slot_t SMOKE_CHA_SLOTS[NUM_SLOTS] = {
    { "hitme_lkup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },  /* 0x5e/0x03 */
    { "hitme_hit",  CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },  /* 0x5f/0x1f */
    { "dir_lkup",   CHA_EV_DIR_LOOKUP,   0x03,                0 },  /* 0x53/0x03 */
    { "clktk",      CHA_EV_CLOCKTICKS,   0x00,                0 },  /* 0x01/0x00 */
};
/* EQ pass (the §5 "if an EQ pass is added" gate): the snoop must fire in BOTH
 * C/D arms, and OSB.LOCAL_READ tells whether the cold arm's snoop rides the
 * speculative broadcast (the mechanism behind cold == warm in TSC). */
static const slot_t SMOKE_EQ_SLOTS[NUM_SLOTS] = {
    { "snp_sent", CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "dir_snp",  CHA_EV_DIR_LOOKUP,  0x01, 0 },   /* Snoop Needed     */
    { "osb_lrd",  CHA_EV_OSB,         0x02, 0 },   /* OSB LOCAL_READ   */
    { "clktk",    CHA_EV_CLOCKTICKS,  0x00, 0 },
};

typedef struct {
    double   cha_net[NUM_SLOTS];  /* WORK - IDLE nets over the probe loads */
    double   m2m_net[NUM_SLOTS];  /* S1_M2M_A order; mem pass only         */
    double   imc_net[IMC_NEV];    /* cas_rd / cas_wr; mem pass only        */
    double   cha_med[NUM_SLOTS];  /* median of PER-ROUND nets (burst-proof */
    double   m2m_med[NUM_SLOTS];  /* verdict statistic; see the comment at */
    double   imc_med[IMC_NEV];    /* smoke_run_pass)                       */
    uint64_t q[3];                /* lat p10 / p50 / p90 ticks             */
    unsigned ops;
} smoke_pass_t;
typedef struct { smoke_pass_t p[SM_N_PASSES]; } smoke_case_t;

#define SMOKE_MAX_ROUNDS 64   /* per-round arrays below; spec uses 16/32   */

/* Median of the per-round WORK-IDLE nets of column @col. The VERDICT uses
 * this, not the window-total sum: one ambient burst (another user's page
 * faults, an IRQ storm) landing inside ONE round's work or idle window shifts
 * the sum by up to ~0.7 events/op, which is enough to flip a §8 gate (0.15 /
 * 0.20 margins) — observed 2026-08-16: each of three runs failed exactly one
 * DIFFERENT pass. The median over 16-32 rounds ignores single-round bursts
 * while still reporting the per-op rate the construction produces in every
 * normal round. The CSV keeps BOTH statistics. */
static double med_rd(const double *w, const double *i, int col, int stride,
                     unsigned rounds, unsigned nlines)
{
    double nets[SMOKE_MAX_ROUNDS];
    for (unsigned rd = 0; rd < rounds; rd++)
        nets[rd] = (w[(size_t)rd * stride + col]
                  - i[(size_t)rd * stride + col]) / (double)nlines;
    plat_dist_t d;
    plat_dist_dbl(nets, rounds, &d);
    return d.p50;
}

/* one (arm, pass) run over fresh slices. The WORK window is the probe loads
 * only — build, prewalk, candidate/victim evicts all stay outside the shutter.
 * Every WORK window is paired with a matched-duration IDLE window on the same
 * cpu; all reported nets are WORK - IDLE (the oq3 methodology). */
static void smoke_run_pass(const arm_t *A, const slot_t *slots, int with_mem,
                           char *lb, unsigned nlines, unsigned rounds,
                           uint64_t *ticks, smoke_pass_t *out,
                           double *cha_pc)
{
    plat_cha_program(g_cha, slots, NUM_SLOTS);
    if (with_mem) m2m_arm(S1_M2M_A);          /* armed while globally frozen */

    int tcpu = A->timed_home ? g_home_cpu : g_req_cpu;
    long long pf_h = plat_cpu_prefetch_disable(g_home_cpu);
    long long pf_r = plat_cpu_prefetch_disable(g_req_cpu);
    unsigned step = (nlines * 5) / 8 | 1;
    host_op_result_t r;
    tot_t tot_w; memset(tot_w, 0, sizeof(tot_w));
    tot_t tot_i; memset(tot_i, 0, sizeof(tot_i));
    uint64_t mw[NUM_SLOTS] = {0}, mi[NUM_SLOTS] = {0};
    uint64_t cw[IMC_NEV]   = {0}, ci[IMC_NEV]   = {0};
    uint64_t ma[NUM_SLOTS], mb[NUM_SLOTS], ca[IMC_NEV], cb[IMC_NEV];
    /* per-round nets, for the burst-proof medians */
    double wrd[SMOKE_MAX_ROUNDS][NUM_SLOTS], ird[SMOKE_MAX_ROUNDS][NUM_SLOTS];
    double wm2[SMOKE_MAX_ROUNDS][NUM_SLOTS], im2[SMOKE_MAX_ROUNDS][NUM_SLOTS];
    double wca[SMOKE_MAX_ROUNDS][IMC_NEV],   ica[SMOKE_MAX_ROUNDS][IMC_NEV];
    memset(wrd, 0, sizeof(wrd)); memset(ird, 0, sizeof(ird));
    memset(wm2, 0, sizeof(wm2)); memset(im2, 0, sizeof(im2));
    memset(wca, 0, sizeof(wca)); memset(ica, 0, sizeof(ica));
    plat_cha_snap_t sa, sb;
    out->ops = 0;

    for (unsigned rd = 0; rd < rounds; rd++) {
        char *slice = lb + (size_t)rd * nlines * PAGE_SIZE;
        for (int st = 0; st < MAX_STEPS && A->build[st] != ST_END; st++)
            exec_step(A->build[st], slice, nlines, rd, NULL, 0);
        /* re-warm TLB/PTE after the build: an evict step flushes the PTE
         * lines, and a cold walk inside the counted window would add a remote
         * PTE read (+1 home lookup) in front of every timed op */
        plat_cpu_pin(tcpu);
        for (unsigned L = 0; L < nlines; L++)
            host_load_cacheable((volatile uint64_t *)prewalk_at(slice, L), &r);
        (void)plat_cpu_ramp();
        plat_cha_snap(g_cha, &sa);
        if (with_mem) { m2m_snap(ma); imc_snap(ca); }
        plat_cha_shutter(g_cha, 0);
        uint64_t w0 = __rdtsc();
        for (unsigned i = 0; i < nlines; i++) {
            unsigned idx = (unsigned)(((uint64_t)i * step) % nlines);
            host_load_cacheable((volatile uint64_t *)line_at(slice, idx), &r);
            ticks[out->ops++] = r.latency_ticks;
        }
        uint64_t w_ticks = __rdtsc() - w0;
        plat_cha_shutter(g_cha, 1); plat_cha_snap(g_cha, &sb); accum(tot_w, &sa, &sb);
        { plat_cha_delta_t d; plat_cha_delta(&sa, &sb, &d);
          for (int e = 0; e < NUM_SLOTS; e++)
              wrd[rd][e] += (double)plat_cha_sum(&d, g_home_pkg, e);
          if (cha_pc)
              for (int i = 0; i < PLAT_CHA_MAX; i++)
                  for (int e = 0; e < NUM_SLOTS; e++)
                      cha_pc[i * NUM_SLOTS + e] +=
                          (double)plat_cha_at(&d, g_home_pkg, i, e); }
        if (with_mem) {
            m2m_snap(mb); imc_snap(cb);
            for (int e = 0; e < NUM_SLOTS; e++) {
                uint64_t dv = dmem(mb[e], ma[e]);
                mw[e] += dv; wm2[rd][e] += (double)dv;
            }
            for (int e = 0; e < IMC_NEV; e++) {
                uint64_t dv = dmem(cb[e], ca[e]);
                cw[e] += dv; wca[rd][e] += (double)dv;
            }
        }
        /* matched idle window */
        plat_cha_snap(g_cha, &sa);
        if (with_mem) { m2m_snap(ma); imc_snap(ca); }
        plat_cha_shutter(g_cha, 0); spin_tsc(w_ticks); plat_cha_shutter(g_cha, 1);
        plat_cha_snap(g_cha, &sb); accum(tot_i, &sa, &sb);
        { plat_cha_delta_t d; plat_cha_delta(&sa, &sb, &d);
          for (int e = 0; e < NUM_SLOTS; e++)
              ird[rd][e] += (double)plat_cha_sum(&d, g_home_pkg, e);
          if (cha_pc)
              for (int i = 0; i < PLAT_CHA_MAX; i++)
                  for (int e = 0; e < NUM_SLOTS; e++)
                      cha_pc[i * NUM_SLOTS + e] -=
                          (double)plat_cha_at(&d, g_home_pkg, i, e); }
        if (with_mem) {
            m2m_snap(mb); imc_snap(cb);
            for (int e = 0; e < NUM_SLOTS; e++) {
                uint64_t dv = dmem(mb[e], ma[e]);
                mi[e] += dv; im2[rd][e] += (double)dv;
            }
            for (int e = 0; e < IMC_NEV; e++) {
                uint64_t dv = dmem(cb[e], ca[e]);
                ci[e] += dv; ica[rd][e] += (double)dv;
            }
        }
    }
    plat_cpu_prefetch_restore(g_home_cpu, pf_h);
    plat_cpu_prefetch_restore(g_req_cpu, pf_r);

    unsigned ops = out->ops ? out->ops : 1;
    for (int e = 0; e < NUM_SLOTS; e++)
        out->cha_net[e] = ((double)home_sum(tot_w, e)
                         - (double)home_sum(tot_i, e)) / ops;
    for (int e = 0; e < NUM_SLOTS; e++)
        out->cha_med[e] = med_rd(&wrd[0][0], &ird[0][0], e, NUM_SLOTS,
                                 rounds, nlines);
    if (with_mem) {
        for (int e = 0; e < NUM_SLOTS; e++)
            out->m2m_net[e] = ((double)mw[e] - (double)mi[e]) / ops;
        for (int e = 0; e < IMC_NEV; e++)
            out->imc_net[e] = ((double)cw[e] - (double)ci[e]) / ops;
        for (int e = 0; e < NUM_SLOTS; e++)
            out->m2m_med[e] = med_rd(&wm2[0][0], &im2[0][0], e, NUM_SLOTS,
                                     rounds, nlines);
        for (int e = 0; e < IMC_NEV; e++)
            out->imc_med[e] = med_rd(&wca[0][0], &ica[0][0], e, IMC_NEV,
                                     rounds, nlines);
    }
    { const double qs[3] = { 0.10, 0.50, 0.90 };
      double qv[3];
      plat_dist_q_u64(ticks, out->ops, qs, qv, 3);
      for (int k = 0; k < 3; k++) out->q[k] = (uint64_t)qv[k]; }
}

/* ---- smoke CSV: result.csv (repo contract) + csv/<name> (spec §2 paths) ---- */
static const char *g_out_dir = NULL;
/* v2 writes the same columns under the spec's frozen hm2_* names (spec
 * section 7); v1's filenames are untouched. */
#define RM_CSV(v1, v2) (g_rm_ctx.on ? (v2) : (v1))

static FILE *smoke_csv_open(const char *rel)
{
    if (!g_out_dir) return NULL;
    char p[1024];
    snprintf(p, sizeof p, "%s/csv", g_out_dir);
    mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/csv/%s", g_out_dir, rel);
    return fopen(p, "w");
}
static void smoke_row(FILE *f, const char *line)
{
    plat_report_csv_row(g_rep, "%s", line);   /* result.csv */
    if (f) { fprintf(f, "%s\n", line); fflush(f); }
}
static void csv_num(char *buf, size_t *off, size_t cap, int have, double v)
{
    if (have) *off += (size_t)snprintf(buf + *off, cap - *off, "%.4f,", v);
    else      *off += (size_t)snprintf(buf + *off, cap - *off, "nan,");
}

/* ---- §6 mini pressure smoke ----
 * The probe arms below: the pressure probe is a bare remote load sweep (the
 * victim warm/evict happens outside the counted window), and the candidate
 * warm is warm_e_fwd WITHOUT the final evict (candidates are never probed, so
 * leaving the line in the requester's cache is fine and skips one evict_hard
 * per ladder point). */
static const arm_t SMOKE_PROBE_ARM =
    { "probe", "", "", { ST_END }, 0, 0, 0 };
static const arm_t SMOKE_CAND_ARM =
    { "cand", "", "", { ST_STORE_HOME, ST_LOAD_REQ, ST_END }, 0, 0, 0 };
static const unsigned PRESS_LADDER[] = { 0, 256, 1024, 4096, 16384, 65536 };
#define PRESS_STEPS ((int)(sizeof(PRESS_LADDER) / sizeof(PRESS_LADDER[0])))
/* Independent probe trials per ladder point; each trial warms a FRESH victim
 * slice, then probes it once. Fresh slices are REQUIRED, not a nicety: the
 * probe deallocates the entry it hits (Table 2-86 DEALLOCATE — the read is
 * served from DRAM with no RspFwdI*), so re-probing the same victims measures
 * the probe's own deallocation, not the candidates. Each trial is also ONE
 * 64-op window, which is maximally burst-sensitive on its own, so the row
 * reports the MEDIAN of the trials (same burst logic as med_rd). */
#define PRESS_PROBES 4

static double med_dbl(const double *v, unsigned n)
{
    plat_dist_t d;
    plat_dist_dbl(v, n, &d);
    return d.p50;
}

static void run_pressure_smoke(const arm_t *vict_arm, unsigned vlines,
                               uint64_t *ticks, FILE *csv_press)
{
    size_t cand_pages = 0;
    for (int i = 1; i < PRESS_STEPS; i++) cand_pages += PRESS_LADDER[i];
    /* one FRESH victim slice per (ladder point, trial) — see PRESS_PROBES */
    size_t vict_pages = (size_t)PRESS_STEPS * PRESS_PROBES * vlines;
    char *vict = numa_alloc_onnode(vict_pages * PAGE_SIZE, g_node);
    char *cand = numa_alloc_onnode(cand_pages * PAGE_SIZE, g_node);
    if (!vict || !cand) {
        fprintf(stderr, "[pressure] vict/cand alloc failed\n");
        if (vict) numa_free(vict, vict_pages * PAGE_SIZE);
        if (cand) numa_free(cand, cand_pages * PAGE_SIZE);
        return;
    }
    /* virgin, home-faulted, mlocked, flushed — same treatment as the lines */
    plat_cpu_pin(g_home_cpu);
    madvise(vict, vict_pages * PAGE_SIZE, MADV_NOHUGEPAGE);
    memset(vict, 0x44, vict_pages * PAGE_SIZE);
    mlock(vict, vict_pages * PAGE_SIZE);
    for (size_t L = 0; L < vict_pages; L++) _mm_clflush(line_at(vict, (unsigned)L));
    madvise(cand, cand_pages * PAGE_SIZE, MADV_NOHUGEPAGE);
    memset(cand, 0x55, cand_pages * PAGE_SIZE);
    mlock(cand, cand_pages * PAGE_SIZE);
    for (size_t L = 0; L < cand_pages; L++) _mm_clflush(line_at(cand, (unsigned)L));
    _mm_mfence();

    plat_report_say(g_rep, "\n==== mini pressure smoke (§6): V=%u victims per "
                    "trial (%d trials, fresh slice each), candidate ladder "
                    "%s ====\n", vlines, PRESS_PROBES,
                    "0,256,1024,4096,16384,65536");
    if (csv_press)
        fprintf(csv_press, "N,victim_hit_per_op,victim_lookup_per_op,"
                "victim_dir_per_op,victim_miss_derived_per_op,"
                "victim_lat_med_ns,verdict\n");

    double hit[PRESS_STEPS], dir[PRESS_STEPS];
    size_t cand_done = 0, vdone = 0;
    for (int i = 0; i < PRESS_STEPS; i++) {
        unsigned N = PRESS_LADDER[i];
        if (N) {
            /* warm N FRESH candidates (cumulative across the ladder) */
            for (int st = 0; st < MAX_STEPS && SMOKE_CAND_ARM.build[st] != ST_END; st++)
                exec_step(SMOKE_CAND_ARM.build[st],
                          cand + cand_done * PAGE_SIZE, N, i, NULL, 0);
            cand_done += N;
        }
        /* probe: PRESS_PROBES independent trials — each warms a FRESH victim
         * slice (warm_e_fwd build) and probes it once. N=0 is the gate. */
        double plk[PRESS_PROBES], ph[PRESS_PROBES], pd[PRESS_PROBES];
        uint64_t pns[PRESS_PROBES];
        for (int pp = 0; pp < PRESS_PROBES; pp++) {
            char *vs = vict + (vdone++) * vlines * PAGE_SIZE;
            for (int st = 0; st < MAX_STEPS && vict_arm->build[st] != ST_END; st++)
                exec_step(vict_arm->build[st], vs, vlines, i, NULL, 0);
            smoke_pass_t P;
            memset(&P, 0, sizeof(P));
            smoke_run_pass(&SMOKE_PROBE_ARM, SMOKE_CHA_SLOTS, 0, vs, vlines,
                           1, ticks, &P, NULL);
            plk[pp] = P.cha_net[0]; ph[pp] = P.cha_net[1]; pd[pp] = P.cha_net[2];
            pns[pp] = host_tsc_to_ns(P.q[1]);
        }
        double lk = med_dbl(plk, PRESS_PROBES), h = med_dbl(ph, PRESS_PROBES);
        dir[i] = med_dbl(pd, PRESS_PROBES); hit[i] = h;
        double mis = lk - h > 0 ? lk - h : 0;
        { plat_dist_t dn; plat_dist_u64(pns, PRESS_PROBES, &dn);
          uint64_t med = (uint64_t)dn.p50;
          char row[512]; const char *v = "info";
          if (i == 0) v = h >= 0.80 ? "gate-hit" : "gate-miss";
          snprintf(row, sizeof row,
                   "%u,%.4f,%.4f,%.4f,%.4f,%lu,%s", N, h, lk, dir[i], mis,
                   (unsigned long)med, v);
          plat_report_say(g_rep, "  N=%-6u hit/op=%.3f lookup/op=%.3f "
                          "dir/op=%.3f miss*/op=%.3f lat_med=%lu ns "
                          "(median of %d probes)\n",
                          N, h, lk, dir[i], mis, (unsigned long)med,
                          PRESS_PROBES);
          if (csv_press) { fprintf(csv_press, "%s\n", row); fflush(csv_press); } }
    }

    /* verdict: pass_possible / flat / ambiguous (flat is NOT a failure) */
    int dropped = 0;
    for (int i = 1; i < PRESS_STEPS; i++)
        if (hit[0] - hit[i] >= 0.30 && dir[i] - dir[0] >= 0.30) dropped = 1;
    const char *pv = hit[0] >= 0.80 ? (dropped ? "pass_possible" : "flat")
                                    : "ambiguous";
    plat_report_say(g_rep, "  pressure verdict: %s%s\n", pv,
                    !strcmp(pv, "flat")
                      ? " (ladder too small or no index conflict — retry with a "
                        "different address family/stride in the ways probe)"
                      : "");
    plat_report_kv(g_rep, "pressure_verdict", "%s", pv);
    plat_report_kv_int(g_rep, "pressure_max_n", PRESS_LADDER[PRESS_STEPS - 1]);

    munlock(vict, vict_pages * PAGE_SIZE);
    munlock(cand, cand_pages * PAGE_SIZE);
    numa_free(vict, vict_pages * PAGE_SIZE);
    numa_free(cand, cand_pages * PAGE_SIZE);
}

/* ---- the four cases + verdicts (§5 / §8) ---- */
static int run_pmon_smoke(char *lines)
{
    unsigned nlines = (unsigned)g_nlines, rounds = (unsigned)g_rounds;
    if (rounds > SMOKE_MAX_ROUNDS) {
        fprintf(stderr, "--rounds %u > %d (per-round median arrays)\n",
                rounds, SMOKE_MAX_ROUNDS);
        return 1;
    }
    static const char *const CASE_NAME[4] = { "A", "B", "C", "D" };
    static const char *const CASE_ARM[4]  = { "warm_e_fwd", "cold_e_flush",
                                              "warm_l_fwd", "cold_l_flush" };
    static const int         CASE_MEM[4]  = { 0, 0, 1, 1 };
    const arm_t *arms[4] = { NULL, NULL, NULL, NULL };
    const arm_t *vict_arm = NULL;
    for (int a = 0; a < NUM_ARMS; a++) {
        if (!strcmp(ARMS[a].name, "warm_e_fwd")) vict_arm = &ARMS[a];
        for (int c = 0; c < 4; c++)
            if (!strcmp(ARMS[a].name, CASE_ARM[c])) arms[c] = &ARMS[a];
    }
    for (int c = 0; c < 4; c++)
        if (!arms[c]) { fprintf(stderr, "arm %s missing\n", CASE_ARM[c]); return 1; }

    m2m_open_all();   /* C/D memory-pass instruments (home socket only) */
    imc_open_all();

    uint64_t *ticks = malloc((size_t)nlines * rounds * sizeof(uint64_t));
    if (!ticks) { fprintf(stderr, "ticks malloc failed\n"); return 1; }
    smoke_case_t S[4];
    memset(S, 0, sizeof(S));

    FILE *csv_main = smoke_csv_open("hitme_pmon_smoke.csv");
    static const char SMOKE_HDR[] =
        "case,pass,home_node,home_cpu,req_cpu,lines,rounds,ops,"
        "hitme_lookup_per_op,hitme_hit_per_op,hitme_miss_derived_per_op,"
        "cha_dir_lookup_per_op,snoops_sent_per_op,osb_local_read_per_op,"
        "m2m_imc_reads_per_op,m2m_dir_lookup_per_op,imc_cas_rd_per_op,"
        "lat_med_ns,lat_p10_ns,lat_p90_ns,"
        "hitme_lookup_med_per_op,hitme_hit_med_per_op,cha_dir_lookup_med_per_op,"
        "m2m_imc_reads_med_per_op,m2m_dir_lookup_med_per_op,imc_cas_rd_med_per_op,"
        "verdict";
    plat_report_csv_header(g_rep, SMOKE_HDR);
    if (csv_main) fprintf(csv_main, "%s\n", SMOKE_HDR);

    plat_report_say(g_rep, "\n==== --pmon-smoke: HitMe PMON-oracle smoke "
                    "(A/B remote read, C/D local dir-gating; home S%d) ====\n",
                    g_home_pkg);
    for (int c = 0; c < 4; c++) {
        const arm_t *A = arms[c];
        char *lbase = lines + (size_t)c * SM_N_PASSES * rounds * nlines * PAGE_SIZE;
        plat_report_say(g_rep, "\n-- case %s: %s (%s, timed %s LOAD) --\n",
                        CASE_NAME[c], A->name,
                        A->timed_home ? "local requester" : "remote requester",
                        A->timed_home ? "HOME" : "REQ");
        smoke_run_pass(A, SMOKE_CHA_SLOTS, 0,
                       lbase + (size_t)SM_P_CHA * rounds * nlines * PAGE_SIZE,
                       nlines, rounds, ticks, &S[c].p[SM_P_CHA], NULL);
        smoke_run_pass(A, SMOKE_EQ_SLOTS, 0,
                       lbase + (size_t)SM_P_EQ * rounds * nlines * PAGE_SIZE,
                       nlines, rounds, ticks, &S[c].p[SM_P_EQ], NULL);
        if (CASE_MEM[c])
            smoke_run_pass(A, SMOKE_CHA_SLOTS, 1,
                           lbase + (size_t)SM_P_MEM * rounds * nlines * PAGE_SIZE,
                           nlines, rounds, ticks, &S[c].p[SM_P_MEM], NULL);

        /* console report (the CSV below is the machine surface) */
        for (int pass = 0; pass < SM_N_PASSES; pass++) {
            if (pass == SM_P_MEM && !CASE_MEM[c]) continue;
            smoke_pass_t *P = &S[c].p[pass];
            const slot_t *sl = (pass == SM_P_EQ) ? SMOKE_EQ_SLOTS : SMOKE_CHA_SLOTS;
            plat_report_say(g_rep, "  pass %-3s ops=%u",
                            pass == SM_P_CHA ? "cha" :
                            pass == SM_P_EQ  ? "eq" : "mem", P->ops);
            for (int e = 0; e < NUM_SLOTS; e++)
                plat_report_say(g_rep, "  %s/op=%.3f", sl[e].name, P->cha_net[e]);
            if (pass == SM_P_MEM) {
                plat_report_say(g_rep, " | ");
                for (int e = 0; e < NUM_SLOTS; e++)
                    plat_report_say(g_rep, " %s/op=%.3f",
                                    S1_M2M_A[e].name, P->m2m_net[e]);
                for (int e = 0; e < IMC_NEV; e++)
                    plat_report_say(g_rep, " %s/op=%.3f", IMC_NM[e], P->imc_net[e]);
            }
            plat_report_say(g_rep, " | lat med/p10/p90=%lu/%lu/%lu ns\n",
                            (unsigned long)host_tsc_to_ns(P->q[1]),
                            (unsigned long)host_tsc_to_ns(P->q[0]),
                            (unsigned long)host_tsc_to_ns(P->q[2]));
        }
    }
    free(ticks);

    /* ---- verdicts (§8; judged on the per-round MEDIANS — see med_rd; the
     * window-total sums are printed next to them for comparison) ---- */
    double h[4] = { S[0].p[SM_P_CHA].cha_med[1], S[1].p[SM_P_CHA].cha_med[1],
                    S[2].p[SM_P_CHA].cha_med[1], S[3].p[SM_P_CHA].cha_med[1] };
    double d[4] = { S[0].p[SM_P_CHA].cha_med[2], S[1].p[SM_P_CHA].cha_med[2],
                    S[2].p[SM_P_CHA].cha_med[2], S[3].p[SM_P_CHA].cha_med[2] };
    double mr[4] = { S[2].p[SM_P_MEM].m2m_med[0], S[3].p[SM_P_MEM].m2m_med[0] };
    double mk[4] = { S[2].p[SM_P_MEM].m2m_med[3], S[3].p[SM_P_MEM].m2m_med[3] };
    int v[4] = {
        h[0] >= 0.85 && d[0] <= 0.20,
        h[1] <= 0.15 && d[1] >= 0.80,
        d[2] <= 0.15 && mr[0] <= 0.15 && mk[0] <= 0.15,
        d[3] >= 0.80 && mr[1] >= 0.80 && mk[1] >= 0.80,
    };
    int all_pass = v[0] && v[1] && v[2] && v[3];

    plat_report_say(g_rep, "\n==== smoke verdicts (spec §8; med = per-round "
                    "median, sum = window total) ====\n");
    plat_report_say(g_rep,
        "A warm remote: hit/op med=%.3f sum=%.3f (>=0.85) dir/op med=%.3f "
        "sum=%.3f (<=0.20) %s\n",
        h[0], S[0].p[SM_P_CHA].cha_net[1],
        d[0], S[0].p[SM_P_CHA].cha_net[2], v[0] ? "PASS" : "FAIL");
    plat_report_say(g_rep,
        "B cold remote: hit/op med=%.3f sum=%.3f (<=0.15) dir/op med=%.3f "
        "sum=%.3f (>=0.80) %s\n",
        h[1], S[1].p[SM_P_CHA].cha_net[1],
        d[1], S[1].p[SM_P_CHA].cha_net[2], v[1] ? "PASS" : "FAIL");
    plat_report_say(g_rep,
        "C warm local:  dir/op med=%.3f sum=%.3f (<=0.15) imc_rd/op med=%.3f "
        "sum=%.3f (<=0.15) m2m_dlk/op med=%.3f sum=%.3f (<=0.15) %s\n",
        d[2], S[2].p[SM_P_CHA].cha_net[2],
        mr[0], S[2].p[SM_P_MEM].m2m_net[0],
        mk[0], S[2].p[SM_P_MEM].m2m_net[3], v[2] ? "PASS" : "FAIL");
    plat_report_say(g_rep,
        "D cold local:  dir/op med=%.3f sum=%.3f (>=0.80) imc_rd/op med=%.3f "
        "sum=%.3f (>=0.80) m2m_dlk/op med=%.3f sum=%.3f (>=0.80) %s\n",
        d[3], S[3].p[SM_P_CHA].cha_net[2],
        mr[1], S[3].p[SM_P_MEM].m2m_net[0],
        mk[1], S[3].p[SM_P_MEM].m2m_net[3], v[3] ? "PASS" : "FAIL");
    plat_report_say(g_rep, "SMOKE VERDICT: %s\n", all_pass ? "PASS" : "FAIL");
    if (!all_pass)
        plat_report_say(g_rep, "gate failed: do NOT proceed to the HitMe "
                        "victim-eviction set — the PMON oracle is not a stable "
                        "discriminator yet (spec §1).\n");

    /* ---- CSV rows: one per (case, pass); a column is nan unless THAT pass
     * measured it (cha/eq/mem measured by SMOKE_CHA_SLOTS/SMOKE_EQ_SLOTS/
     * S1_M2M_A respectively; the mem pass also programs SMOKE_CHA_SLOTS, so
     * its hitme/dir columns are filled too). ---- */
    for (int c = 0; c < 4; c++) {
        for (int pass = 0; pass < SM_N_PASSES; pass++) {
            if (pass == SM_P_MEM && !CASE_MEM[c]) continue;
            smoke_pass_t *P = &S[c].p[pass];
            int is_cha = (pass == SM_P_CHA), is_eq = (pass == SM_P_EQ),
                is_mem = (pass == SM_P_MEM);
            char buf[768]; size_t off = 0;
            off += (size_t)snprintf(buf + off, sizeof buf - off,
                                    "%s,%s,%d,%d,%d,%u,%u,%u,",
                                    CASE_NAME[c],
                                    is_cha ? "cha" : is_eq ? "eq" : "mem",
                                    g_home_pkg, g_home_cpu, g_req_cpu, nlines,
                                    rounds, P->ops);
            double lk = P->cha_net[0], hh = P->cha_net[1];
            int have_hitme = !is_eq;
            csv_num(buf, &off, sizeof buf, have_hitme, lk);
            csv_num(buf, &off, sizeof buf, have_hitme, hh);
            csv_num(buf, &off, sizeof buf, have_hitme,
                    lk - hh > 0 ? lk - hh : 0);
            csv_num(buf, &off, sizeof buf, have_hitme || is_mem, P->cha_net[2]);
            csv_num(buf, &off, sizeof buf, is_eq, P->cha_net[0]);  /* snp_sent */
            csv_num(buf, &off, sizeof buf, is_eq, P->cha_net[2]);  /* osb_lrd  */
            csv_num(buf, &off, sizeof buf, is_mem, P->m2m_net[0]);
            csv_num(buf, &off, sizeof buf, is_mem, P->m2m_net[3]);
            csv_num(buf, &off, sizeof buf, is_mem, P->imc_net[0]);
            off += (size_t)snprintf(buf + off, sizeof buf - off, "%lu,%lu,%lu,",
                                    (unsigned long)host_tsc_to_ns(P->q[1]),
                                    (unsigned long)host_tsc_to_ns(P->q[0]),
                                    (unsigned long)host_tsc_to_ns(P->q[2]));
            /* per-round medians — the burst-proof statistic the verdict uses */
            csv_num(buf, &off, sizeof buf, have_hitme, P->cha_med[0]);
            csv_num(buf, &off, sizeof buf, have_hitme, P->cha_med[1]);
            csv_num(buf, &off, sizeof buf, have_hitme || is_mem, P->cha_med[2]);
            csv_num(buf, &off, sizeof buf, is_mem, P->m2m_med[0]);
            csv_num(buf, &off, sizeof buf, is_mem, P->m2m_med[3]);
            csv_num(buf, &off, sizeof buf, is_mem, P->imc_med[0]);
            const char *ver;
            if (is_eq) ver = "info";
            else if (c == 0) ver = v[0] ? "PASS" : "FAIL";
            else if (c == 1) ver = v[1] ? "PASS" : "FAIL";
            else if (c == 2) ver = is_cha ? (d[2] <= 0.15 ? "PASS" : "FAIL")
                              : (mr[0] <= 0.15 && mk[0] <= 0.15 ? "PASS" : "FAIL");
            else             ver = is_cha ? (d[3] >= 0.80 ? "PASS" : "FAIL")
                              : (mr[1] >= 0.80 && mk[1] >= 0.80 ? "PASS" : "FAIL");
            off += (size_t)snprintf(buf + off, sizeof buf - off, "%s", ver);
            smoke_row(csv_main, buf);
        }
    }

    plat_report_kv_bool(g_rep, "smoke_a_pass", v[0]);
    plat_report_kv_bool(g_rep, "smoke_b_pass", v[1]);
    plat_report_kv_bool(g_rep, "smoke_c_pass", v[2]);
    plat_report_kv_bool(g_rep, "smoke_d_pass", v[3]);
    plat_report_kv_bool(g_rep, "smoke_all_pass", all_pass);

    if (all_pass && !g_no_pressure && vict_arm) {
        uint64_t *ptk = malloc((size_t)g_nlines * sizeof(uint64_t));
        FILE *csv_press = smoke_csv_open("hitme_pmon_smoke_pressure.csv");
        run_pressure_smoke(vict_arm, (unsigned)g_nlines, ptk, csv_press);
        if (csv_press) fclose(csv_press);
        free(ptk);
    } else if (!all_pass) {
        plat_report_say(g_rep, "mini pressure ladder SKIPPED: A-D verdicts "
                        "did not all pass.\n");
    } else if (g_no_pressure) {
        plat_report_say(g_rep, "mini pressure ladder SKIPPED: --no-pressure.\n");
    }

    if (csv_main) fclose(csv_main);
    return 0;
}

/* ================= --hitme-size / --hitme-ways =============================
 * Spec: doc/specs/done/2026-08-16-hitme-size-ways-ds.zh.md. Uses the validated
 * PMON oracle (--pmon-smoke) to find a candidate address family that
 * displaces warm_e_fwd victim entries, then (--hitme-ways) shrinks the
 * evicting group toward an apparent conflict cardinality.
 *
 * Stage A (--hitme-size): per (family, candidate-arm, N, trial) — fresh
 * victim slice warm_e_fwd, warm N candidates, probe the victims once. The
 * victim probe DEALLOCATES the entry it hits (Table 2-86), so every trial
 * uses a freshly warmed slice. Verdicts follow §4.7 on per-trial medians.
 * Stage B (--target-cha >= 0): two pool calibrations (candidate-family pool
 * and a one-per-page victim pool) attribute each line to its home CHA with
 * plat_cha_snap_slot; the formal run then uses a FRESH pool whose indices map
 * by the same PA-layout offsets (§5.2). Victim lines and candidate lines come
 * from separate buffers so a candidate warm can never prefetch a victim.
 * Stage C (--hitme-ways): group search + deterministic seeded shrink + the
 * §6.3 verification battery. "ways" is only reported when a small 1-minimal
 * group survives verification — otherwise aggregate_capacity at best.
 */

enum { HM_F_LINEAR_4K = 0, HM_F_SAME_4K, HM_F_SAME_2M,
       HM_F_S1, HM_F_S2, HM_F_S4, HM_F_S8, HM_F_S3, HM_F_S17, HM_F_N };
static const struct { const char *name; int stride; /* 0 = page/region-strided */ }
HM_FAMS[HM_F_N] = {
    { "linear_4k",      0 },   /* one line per 4 KiB page, offset rotates   */
    { "same_4k_offset", 0 },   /* one line per page, offset 0 fixed         */
    { "same_2m_offset", 0 },   /* one line per 2 MiB region, offset 0 (sparse) */
    { "stride_1",       1 },   /* dense, consecutive lines                  */
    { "stride_2",       2 },   /* freeze PA[6]                              */
    { "stride_4",       4 },   /* freeze PA[6:7]                            */
    { "stride_8",       8 },   /* freeze PA[6:8]                            */
    { "stride_3",       3 },   /* odd-stride control                        */
    { "stride_17",      17 },  /* concentrated candidates                   */
};
static char *hm_fam_line(char *base, int fam, size_t k)
{
    switch (fam) {
    case HM_F_LINEAR_4K: return base + k * PAGE_SIZE + (k & 31) * 128;
    case HM_F_SAME_4K:   return base + k * PAGE_SIZE;
    case HM_F_SAME_2M:   return base + k * PAGE_2M;
    default:             return base + k * (size_t)HM_FAMS[fam].stride * LINE_SIZE;
    }
}
static size_t hm_fam_span(int fam, size_t n)
{
    switch (fam) {
    case HM_F_LINEAR_4K: case HM_F_SAME_4K: return n * PAGE_SIZE;
    case HM_F_SAME_2M:   return n * PAGE_2M;
    default:             return n * (size_t)HM_FAMS[fam].stride * LINE_SIZE;
    }
}

#define HM_MAX_SWEEP  16
#define HM_MAX_TRIALS 64
#define HM_MAX_TESTS  8192    /* ways: attempt budget (fresh victim per test) */
#define HM_SHRINK_CAP 4096    /* ways: shrink only below this group size      */
/* |clktk med|/op beyond this = bogus window. The ambient clocktick difference
 * between the WORK and IDLE windows is a PER-WINDOW quantity, so dividing it by
 * ops makes the per-op figure scale as 1/V. This bound was calibrated at V=64;
 * scale it by 64/V so a small-V run is not flagged for noise it cannot avoid
 * (V=1 measured |clktk/op| up to ~34.5e3 on a run whose dmesg foreign-writer
 * count was unchanged and whose hit/dir medians were exactly 1.0000/0.0000). */
#define HM_CLKTK_LIMIT 5000.0
#define HM_CLKTK_LIM_V(v) (HM_CLKTK_LIMIT * 64.0 / (double)((v) ? (v) : 1))

static uint64_t g_hm_sw[HM_MAX_SWEEP];

static int hm_parse_u64_list(const char *s, uint64_t *out, int max,
                             const char *what)
{
    char *copy = strdup(s);
    int n = 0;
    if (!copy) return -1;
    for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
        char *end = NULL;
        unsigned long long v = strtoull(tok, &end, 0);
        if (!end || *end) {
            fprintf(stderr, "bad %s entry: %s\n", what, tok);
            free(copy); return -1;
        }
        if (n >= max) {
            fprintf(stderr, "too many %s entries (max %d)\n", what, max);
            free(copy); return -1;
        }
        out[n++] = v;
    }
    free(copy);
    return n;
}
static int hm_pick_list(const char *sel, const char *const *names, int max,
                        int *out, const char *what)
{
    int n = 0;
    if (!strcmp(sel, "all")) {
        for (int i = 0; i < max; i++) out[n++] = i;
        return n;
    }
    char *copy = strdup(sel);
    for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
        int found = 0;
        for (int i = 0; i < max; i++)
            if (!strcmp(tok, names[i])) { out[n++] = i; found = 1; break; }
        if (!found) {
            fprintf(stderr, "unknown %s: %s\n", what, tok);
            free(copy); return -1;
        }
    }
    free(copy);
    return n;
}
static int hm_pick_fams(int *out)
{
    static const char *names[HM_F_N] = {
        "linear_4k", "same_4k_offset", "same_2m_offset",
        "stride_1", "stride_2", "stride_4", "stride_8", "stride_3", "stride_17" };
    return hm_pick_list(g_hm_family, names, HM_F_N, out, "--family");
}
static int hm_pick_arms(int *out)
{
    static const char *names[HM_A_N] = {
        "alloc_fwd", "noalloc_dram", "home_touch_kill" };
    return hm_pick_list(g_hm_carm, names, HM_A_N, out, "--candidate-arm");
}

/* ---- family-aware candidate builds ---- */
static void hm_step_idx(step_t st, int fam, char *base, const size_t *idx,
                        size_t n, unsigned rd)
{
    host_op_result_t r;
    switch (st) {
    case ST_STORE_HOME:
        plat_cpu_pin(g_home_cpu);
        for (size_t i = 0; i < n; i++)
            host_store_cacheable((volatile uint64_t *)hm_fam_line(base, fam, idx[i]),
                                 (uint64_t)rd << 32 | (i + 1), &r);
        break;
    case ST_LOAD_REQ:
        plat_cpu_pin(g_req_cpu);
        for (size_t i = 0; i < n; i++)
            host_load_cacheable((volatile uint64_t *)hm_fam_line(base, fam, idx[i]), &r);
        break;
    case ST_LOAD_HOME:
        plat_cpu_pin(g_home_cpu);
        for (size_t i = 0; i < n; i++)
            host_load_cacheable((volatile uint64_t *)hm_fam_line(base, fam, idx[i]), &r);
        break;
    case ST_FLUSH_HOME:
        plat_cpu_pin(g_home_cpu);
        for (size_t i = 0; i < n; i++)
            _mm_clflush((void *)hm_fam_line(base, fam, idx[i]));
        break;
    case ST_EVICT_REQ:
        plat_cpu_pin(g_req_cpu);
        evict_hard(g_evict_buf[plat_cpu_pkg(g_req_cpu)], g_evict_bytes);
        break;
    case ST_EVICT_HOME:
        plat_cpu_pin(g_home_cpu);
        evict_hard(g_evict_buf[g_home_pkg], g_evict_bytes);
        break;
    default: break;
    }
    _mm_mfence();
}
static void hm_cand_build_idx(const step_t *build, int fam, char *base,
                              const size_t *idx, size_t n, unsigned rd)
{
    /* CHUNKED build (2026-08-16 cand-oracle finding): the legacy phase-
     * separated order (store ALL n from home, then load ALL n from the
     * requester) only allocates a HitMe entry for lines still in the home
     * core's private cache when their load arrives — ~32K lines — so any
     * larger n added NO pressure and the whole first Stage-A sweep ran flat
     * by construction. Interleaving store/load in chunks << home L2 keeps
     * every load a core-to-core forward. --cand-chunk 0 restores the legacy
     * order as a control. */
    size_t C = g_hm_chunk > 0 ? (size_t)g_hm_chunk : (n ? n : 1);
    for (size_t o = 0; o < n; o += C) {
        size_t c = n - o < C ? n - o : C;
        for (int st = 0; st < MAX_STEPS && build[st] != ST_END; st++)
            hm_step_idx(build[st], fam, base, idx ? idx + o : NULL, c, rd);
    }
    if (g_hm_cand_evict) hm_step_idx(ST_EVICT_REQ, fam, base, idx, n, rd);
}
static void hm_cand_build(const step_t *build, int fam, char *base, size_t n,
                          unsigned rd)
{
    /* identity indices over the family span */
    size_t *idx = malloc(n * sizeof(size_t));
    if (!idx) { hm_cand_build_idx(build, fam, base, NULL, 0, rd); return; }
    for (size_t i = 0; i < n; i++) idx[i] = i;
    hm_cand_build_idx(build, fam, base, idx, n, rd);
    free(idx);
}

/* ---- victim LIST warm/probe (target-CHA mode: victims are arbitrary
 * addresses from the calibrated victim pool) ---- */
static void hm_vict_list_warm(char **vlist, unsigned V)
{
    host_op_result_t r;
    plat_cpu_pin(g_home_cpu);
    for (unsigned i = 0; i < V; i++)
        host_store_cacheable((volatile uint64_t *)vlist[i], (uint64_t)i + 1, &r);
    plat_cpu_pin(g_req_cpu);
    for (unsigned i = 0; i < V; i++)
        host_load_cacheable((volatile uint64_t *)vlist[i], &r);
    evict_hard(g_evict_buf[plat_cpu_pkg(g_req_cpu)], g_evict_bytes);
    _mm_mfence();
}
/* POSITIVE CONTROL (--victim-kill): a HOME-socket load of the victim lines.
 * A local request that receives a forward converts (kills) the entry, so this
 * is the documented, construction-independent way to destroy a live HitMe
 * entry. Runs OUTSIDE the counted window, exactly where candidate pressure
 * would sit, so the only difference from a normal trial is the kill itself.
 *
 * --victim-kill-flush appends a home CLFLUSH. The plain touch kills the entry
 * but LEAVES the line in the home socket's cache, so the probe's post-kill
 * miss is serviced by an SF hit + local forward and never reads the in-memory
 * directory (measured 2026-08-16: hit 0.94 -> 0.00 with dir stuck at ~0.08 and
 * latency FALLING 189 -> 145 ns). The clflush removes that local sharer, so
 * the same dead entry must now surface as a real DIR_LOOKUP. */
static void hm_vict_list_home_touch(char **vlist, unsigned V)
{
    host_op_result_t r;
    plat_cpu_pin(g_home_cpu);
    for (unsigned i = 0; i < V; i++)
        host_load_cacheable((volatile uint64_t *)vlist[i], &r);
    _mm_mfence();
    if (g_hm_vkill_flush) {
        for (unsigned i = 0; i < V; i++) _mm_clflush((void *)vlist[i]);
        _mm_mfence();
    }
}
/* one WORK-IDLE window over the victim list, SMOKE_CHA_SLOTS, per-CHA nets */
static void hm_vict_list_probe(char **vlist, unsigned V, uint64_t *ticks,
                               smoke_pass_t *out, double *cha_pc)
{
    /* v2 (spec 2026-08-22-hitme-remote-m-oracle sections 1.2 / 5.1) moves the
     * timed load to the HOME core and swaps CLOCKTICKS for SNOOPS_SENT. Both
     * are inert while the mode is off: g_rm_ctx is zeroed, so the expressions
     * below reduce to g_req_cpu and SMOKE_CHA_SLOTS. */
    int pcpu = g_rm_ctx.on ? g_rm_ctx.probe_cpu : g_req_cpu;
    const slot_t *pslots = g_rm_ctx.probe_slots ? g_rm_ctx.probe_slots
                                                : SMOKE_CHA_SLOTS;
    plat_cha_program(g_cha, pslots, NUM_SLOTS);
    long long pf_h = plat_cpu_prefetch_disable(g_home_cpu);
    long long pf_r = plat_cpu_prefetch_disable(g_req_cpu);
    host_op_result_t r;
    /* warm the PTE/TLB for every victim page BEFORE the counted window — the
     * victim warm's evict_hard flushed the TLB, and a cold page walk inside
     * the window would add a remote PTE read per op. Use the +2048 helper
     * line, never the victim line itself (that would hit L1 in the sweep). */
    plat_cpu_pin(pcpu);
    for (unsigned i = 0; i < V; i++) {
        char *pg = (char *)((uintptr_t)vlist[i] & ~(uintptr_t)(PAGE_SIZE - 1));
        size_t off = (size_t)((uintptr_t)vlist[i] & (PAGE_SIZE - 1));
        host_load_cacheable((volatile uint64_t *)(pg + ((off + 2048) & 4095)), &r);
    }
    (void)plat_cpu_ramp();
    plat_cha_snap_t sa, sb;
    tot_t tot_w; memset(tot_w, 0, sizeof(tot_w));
    tot_t tot_i; memset(tot_i, 0, sizeof(tot_i));
    out->ops = 0;
    plat_cha_snap(g_cha, &sa);
    plat_cha_shutter(g_cha, 0);
    uint64_t w0 = __rdtsc();
    for (unsigned i = 0; i < V; i++) {
        host_load_cacheable((volatile uint64_t *)vlist[i], &r);
        ticks[out->ops++] = r.latency_ticks;
    }
    uint64_t w_ticks = __rdtsc() - w0;
    plat_cha_shutter(g_cha, 1); plat_cha_snap(g_cha, &sb); accum(tot_w, &sa, &sb);
    { plat_cha_delta_t d; plat_cha_delta(&sa, &sb, &d);
      if (cha_pc)
          for (int i = 0; i < PLAT_CHA_MAX; i++)
              for (int e = 0; e < NUM_SLOTS; e++)
                  cha_pc[i * NUM_SLOTS + e] +=
                      (double)plat_cha_at(&d, g_home_pkg, i, e); }
    plat_cha_snap(g_cha, &sa);
    plat_cha_shutter(g_cha, 0); spin_tsc(w_ticks); plat_cha_shutter(g_cha, 1);
    plat_cha_snap(g_cha, &sb); accum(tot_i, &sa, &sb);
    { plat_cha_delta_t d; plat_cha_delta(&sa, &sb, &d);
      if (cha_pc)
          for (int i = 0; i < PLAT_CHA_MAX; i++)
              for (int e = 0; e < NUM_SLOTS; e++)
                  cha_pc[i * NUM_SLOTS + e] -=
                      (double)plat_cha_at(&d, g_home_pkg, i, e); }
    plat_cpu_prefetch_restore(g_home_cpu, pf_h);
    plat_cpu_prefetch_restore(g_req_cpu, pf_r);
    unsigned ops = out->ops ? out->ops : 1;
    for (int e = 0; e < NUM_SLOTS; e++) {
        out->cha_net[e] = ((double)home_sum(tot_w, e)
                         - (double)home_sum(tot_i, e)) / ops;
        out->cha_med[e] = out->cha_net[e];   /* single window: med == net */
    }
    { const double qs[3] = { 0.10, 0.50, 0.90 };
      double qv[3];
      plat_dist_q_u64(ticks, out->ops, qs, qv, 3);
      for (int k = 0; k < 3; k++) out->q[k] = (uint64_t)qv[k]; }
}

/* ---- Stage B calibration: per-line home-CHA attribution ---- */
static int hm_calibrate(int fam, char *pool, size_t pool_lines, int *map)
{
    const unsigned B = 64;
    host_op_result_t r;
    uint64_t s0[PLAT_CHA_MAX], s1[PLAT_CHA_MAX];
    plat_cha_program(g_cha, SMOKE_CHA_SLOTS, NUM_SLOTS);
    long long pf_h = plat_cpu_prefetch_disable(g_home_cpu);
    long long pf_r = plat_cpu_prefetch_disable(g_req_cpu);
    for (size_t b0 = 0; b0 < pool_lines; b0 += B) {
        size_t n = pool_lines - b0 < B ? pool_lines - b0 : B;
        plat_cpu_pin(g_home_cpu);
        for (size_t k = 0; k < n; k++)
            host_store_cacheable((volatile uint64_t *)hm_fam_line(pool, fam, b0 + k),
                                 (uint64_t)(b0 + k + 1), &r);
        plat_cpu_pin(g_req_cpu);
        for (size_t k = 0; k < n; k++)
            host_load_cacheable((volatile uint64_t *)hm_fam_line(pool, fam, b0 + k), &r);
        evict_hard(g_evict_buf[plat_cpu_pkg(g_req_cpu)], g_evict_bytes);
        for (size_t k = 0; k < n; k++) {
            plat_cha_snap_slot(g_cha, g_home_pkg, 1, s0);  /* slot 1 = hit */
            plat_cha_shutter(g_cha, 0);
            host_load_cacheable((volatile uint64_t *)hm_fam_line(pool, fam, b0 + k), &r);
            plat_cha_shutter(g_cha, 1);
            plat_cha_snap_slot(g_cha, g_home_pkg, 1, s1);
            int best = -1;
            uint64_t bestd = 0;
            for (int i = 0; i < PLAT_CHA_MAX; i++) {
                uint64_t d = (s1[i] - s0[i]) & 0xFFFFFFFFFFFFULL;
                if (d >> 40) d = 0;
                if (d > bestd) { bestd = d; best = i; }
            }
            map[b0 + k] = bestd ? best : -1;
        }
    }
    plat_cpu_prefetch_restore(g_home_cpu, pf_h);
    plat_cpu_prefetch_restore(g_req_cpu, pf_r);
    return 0;
}

/* ---- hand the run dir back to the invoking user ----
 * The tool runs under sudo, so everything it writes is root-owned; the Python
 * analyzer (run as the normal user) must overwrite summary.md/verdict.json and
 * create plots/. chown the out-dir to $SUDO_UID at the end (execlp passes the
 * dir as one argv slot — no shell, no quoting hazard). */
static void hm_handoff_owner(void)
{
    const char *su = getenv("SUDO_UID");
    if (!su) return;
    pid_t pid = fork();
    if (pid == 0) {
        execlp("chown", "chown", "-R", su, g_out_dir, (char *)NULL);
        _exit(0);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

/* ---- contamination witness: foreign writers of the global freeze MSR ---- */
static int hm_dmesg_foreign(void)
{
    FILE *p = popen("dmesg 2>/dev/null | grep '0x2ff0 by' "
                    "| grep -vc 'by hitme_warm_cold'", "r");
    int n = -1;
    if (p) {
        if (fscanf(p, "%d", &n) != 1) n = -1;
        pclose(p);
    }
    return n;
}

/* ---- 2 MiB-aligned pool buffers: the Stage-B map transfers between the
 * calibration pool and the fresh formal pool only if both have identical low
 * PA bits, so every pool base is aligned to 2 MiB. ---- */
typedef struct {
    char  *base;    /* 2 MiB-aligned */
    char  *raw;     /* allocator pointer (may differ by the alignment head) */
    size_t bytes;   /* span of base */
    int    sparse;
} hm_buf_t;
static void hm_buf_alloc(hm_buf_t *b, int fam, size_t n, int node)
{
    memset(b, 0, sizeof *b);
    b->bytes = hm_fam_span(fam, n);
    b->sparse = (fam == HM_F_SAME_2M);
    size_t total = b->bytes + PAGE_2M;
    if (b->sparse) {
        b->raw = mmap(NULL, total, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (b->raw == MAP_FAILED) { b->raw = NULL; return; }
        unsigned long nid = 1UL << node;
        if (mbind(b->raw, total, MPOL_BIND, &nid, sizeof nid * 8, 0) != 0)
            fprintf(stderr, "[hm] mbind failed (default policy)\n");
    } else {
        b->raw = numa_alloc_onnode(total, node);
        if (!b->raw) return;
        madvise(b->raw, total, MADV_NOHUGEPAGE);
    }
    b->base = (char *)(((uintptr_t)b->raw + PAGE_2M - 1) & ~(uintptr_t)(PAGE_2M - 1));
}
static void hm_buf_init(hm_buf_t *b, int fam, size_t n)
{
    if (!b->raw) return;
    plat_cpu_pin(g_home_cpu);
    if (b->sparse) {
        for (size_t k = 0; k < n; k++) {
            volatile char *l = hm_fam_line(b->base, fam, k);
            *l = 0x55;                     /* fault the page, home cpu */
            _mm_clflush((void *)l);
        }
    } else {
        memset(b->base, 0x55, b->bytes);
        for (size_t k = 0; k < n; k++)
            _mm_clflush((void *)hm_fam_line(b->base, fam, k));
        if (mlock(b->base, b->bytes) != 0)
            fprintf(stderr, "[hm] mlock failed (swap risk)\n");
    }
    _mm_mfence();
}
static void hm_buf_free(hm_buf_t *b)
{
    if (!b->raw) return;
    size_t total = b->bytes + PAGE_2M;
    if (b->sparse) munmap(b->raw, total);
    else { munlock(b->base, b->bytes); numa_free(b->raw, total); }
    memset(b, 0, sizeof *b);
}

/* ---- Stage A: the aggregate/stride capacity sweep ---- */
typedef struct {
    const char *name;
    const char *ver;
    uint64_t cross_n;
    double al_drop, al_rise, na_drop, na_rise, n0_hit, n0_dir;
    int gate_ok, contam;
} hm_fv_t;

static int run_hitme_size(char *vict_pool)
{
    int fams[HM_F_N], arms[HM_A_N];
    int n_fams = hm_pick_fams(fams);
    int n_arms = hm_pick_arms(arms);
    int nsw = hm_parse_u64_list(g_hm_sweep, g_hm_sw, HM_MAX_SWEEP, "--sweep");
    if (n_fams <= 0 || n_arms <= 0 || nsw <= 0) return 1;
    unsigned V = (unsigned)g_hm_victims, T = (unsigned)g_hm_trials;
    if (V < 1 || T < 1 || T > HM_MAX_TRIALS) {
        fprintf(stderr, "--victims >= 1 and 1 <= --trials <= %d\n", HM_MAX_TRIALS);
        return 1;
    }
    uint64_t maxN = 0;
    for (int s = 0; s < nsw; s++)
        if (g_hm_sw[s] > maxN) maxN = g_hm_sw[s];
    const arm_t *vict_arm = NULL;
    for (int a = 0; a < NUM_ARMS; a++)
        if (!strcmp(ARMS[a].name, "warm_e_fwd")) vict_arm = &ARMS[a];
    if (!vict_arm) { fprintf(stderr, "warm_e_fwd arm missing\n"); return 1; }

    FILE *csv_sw = smoke_csv_open("hitme_size_sweep.csv");
    FILE *csv_pc = smoke_csv_open("hitme_size_per_cha.csv");
    FILE *csv_tr = smoke_csv_open("hitme_size_trials.csv");
    static const char HM_SIZE_HDR[] =
        "family,arm,N,trials,victim_lines,victim_lookup_med_per_op,"
        "victim_hit_med_per_op,victim_dir_med_per_op,"
        "victim_miss_derived_med_per_op,victim_lat_med_ns,"
        "victim_lat_p10_ns,victim_lat_p90_ns,home_cha_hot,"
        "home_cha_hit_share,verdict";
    plat_report_csv_header(g_rep, HM_SIZE_HDR);
    if (csv_sw) fprintf(csv_sw, "%s\n", HM_SIZE_HDR);
    if (csv_pc)
        fprintf(csv_pc, "family,arm,N,cha,hit_count,dir_count,lookup_count\n");
    if (csv_tr)
        fprintf(csv_tr, "family,arm,N,trial,lookup_per_op,hit_per_op,"
                "dir_per_op,clktk_per_op,lat_med_ns\n");

    uint64_t *ticks = malloc((size_t)V * sizeof(uint64_t));
    if (!ticks) { fprintf(stderr, "ticks alloc failed\n"); return 1; }
    int dmesg0 = hm_dmesg_foreign();
    plat_report_say(g_rep, "\n==== --hitme-size: %d family(ies) x %d arm(s) x "
                    "%d sweep point(s), %u victims x %u trials, target-cha %d "
                    "(<0 = socket sum) ====\n",
                    n_fams, n_arms, nsw, V, T, g_hm_target_cha);

    hm_fv_t fv[HM_F_N];
    memset(fv, 0, sizeof(fv));

    for (int fi = 0; fi < n_fams; fi++) {
        int fam = fams[fi];
        fv[fi].name = HM_FAMS[fam].name;

        /* ---- Stage B pools (only when --target-cha >= 0) ---- */
        int *map = NULL, *vmap = NULL;
        hm_buf_t pool, vpool, cand;
        memset(&pool, 0, sizeof pool); memset(&vpool, 0, sizeof vpool);
        memset(&cand, 0, sizeof cand);
        size_t plines = 0, n_bk = 0, n_vp = 0;
        size_t *bidx = NULL, *vpage = NULL;
        if (g_hm_target_cha >= 0) {
            plines = (size_t)g_hm_pool_lines;
            if (plines < 1) { fprintf(stderr, "--pool-lines must be >= 1\n"); return 1; }
            if (maxN && plines < maxN) {
                fprintf(stderr, "[%s] --pool-lines %zu < max sweep N %llu: the "
                        "candidate map cannot cover the sweep\n",
                        fv[fi].name, plines, (unsigned long long)maxN);
                return 1;
            }
            hm_buf_alloc(&pool, fam, plines, g_node);
            map = calloc(plines, sizeof(int));
            if (!pool.raw || !map) { fprintf(stderr, "calib pool alloc failed\n"); return 1; }
            hm_buf_init(&pool, fam, plines);
            plat_report_say(g_rep, "  [%s] calibrating %zu candidate lines "
                            "(home-CHA attribution)...\n", fv[fi].name, plines);
            hm_calibrate(fam, pool.base, plines, map);
            /* one-per-page victim pool, calibrated separately */
            hm_buf_alloc(&vpool, HM_F_LINEAR_4K, plines, g_node);
            vmap = calloc(plines, sizeof(int));
            if (!vpool.raw || !vmap) { fprintf(stderr, "victim pool alloc failed\n"); return 1; }
            hm_buf_init(&vpool, HM_F_LINEAR_4K, plines);
            hm_calibrate(HM_F_LINEAR_4K, vpool.base, plines, vmap);
            /* buckets */
            bidx = malloc(plines * sizeof(size_t));
            vpage = malloc(plines * sizeof(size_t));
            /* Scan the WHOLE pool for target-CHA lines. The old `k < maxN`
             * guard existed only because the formal pool below was sized maxN,
             * which made the n_bk >= maxN requirement unsatisfiable: at most
             * maxN indices were examined and only ~1/16 of them (one SNC
             * cluster's CHAs) hash to the target, so --target-cha could never
             * start (measured 2026-08-16: pool 262144 -> bucket 11462, and
             * pool 524288 with maxN 16384 -> bucket 1017). The formal pool is
             * now sized plines, so any pool index is a valid candidate. */
            for (size_t k = 0; k < plines; k++) {
                if (map[k] == g_hm_target_cha) bidx[n_bk++] = k;
                if (vmap[k] == g_hm_target_cha) vpage[n_vp++] = k;
            }
            if (n_bk < maxN) {
                fprintf(stderr, "[%s] candidate bucket for CHA %d has %zu lines "
                        "< maxN %llu — enlarge --pool-lines\n",
                        fv[fi].name, g_hm_target_cha, n_bk,
                        (unsigned long long)maxN);
                return 1;
            }
            if (n_vp < V) {
                fprintf(stderr, "[%s] victim bucket for CHA %d has %zu pages "
                        "< V=%u — enlarge --pool-lines\n",
                        fv[fi].name, g_hm_target_cha, n_vp, V);
                return 1;
            }
            /* the FORMAL pool is fresh (§5.2); the map transfers because both
             * bases are 2 MiB-aligned (identical PA low bits) — which also
             * requires the SAME LAYOUT, so it is sized plines (not maxN) and
             * bidx's pool indices address it directly. */
            if (maxN) {
                hm_buf_alloc(&cand, fam, plines, g_node);
                if (!cand.raw) { fprintf(stderr, "formal pool alloc failed\n"); return 1; }
                hm_buf_init(&cand, fam, plines);
            }
        } else if (maxN) {
            hm_buf_alloc(&cand, fam, maxN, g_node);
            if (!cand.raw) { fprintf(stderr, "candidate buffer failed\n"); return 1; }
            hm_buf_init(&cand, fam, maxN);
        }

        int gate_ok = 1, contam = 0;
        double al_hit[HM_MAX_SWEEP], al_dir[HM_MAX_SWEEP];
        double na_hit[HM_MAX_SWEEP], na_dir[HM_MAX_SWEEP];
        memset(al_hit, 0, sizeof al_hit); memset(al_dir, 0, sizeof al_dir);
        memset(na_hit, 0, sizeof na_hit); memset(na_dir, 0, sizeof na_dir);

        for (int ai = 0; ai < n_arms; ai++) {
            int arm = arms[ai];
            const step_t *build = HM_ARMS[arm].build;
            for (int si = 0; si < nsw; si++) {
                uint64_t N = g_hm_sw[si];
                double tl[HM_MAX_TRIALS], th[HM_MAX_TRIALS], td[HM_MAX_TRIALS],
                       tck[HM_MAX_TRIALS];
                uint64_t tns[HM_MAX_TRIALS];
                double pc[PLAT_CHA_MAX][NUM_SLOTS];
                memset(pc, 0, sizeof pc);
                for (unsigned t = 0; t < T; t++) {
                    smoke_pass_t P;
                    memset(&P, 0, sizeof P);
                    if (g_hm_target_cha >= 0) {
                        char **vl = malloc((size_t)V * sizeof(char *));
                        for (unsigned i = 0; i < V; i++)
                            vl[i] = hm_fam_line(vpool.base, HM_F_LINEAR_4K,
                                                vpage[(t * V + i) % n_vp]);
                        if (g_hm_press_first && N)
                            hm_cand_build_idx(build, fam, cand.base, bidx,
                                              (size_t)N, (unsigned)t);
                        hm_vict_list_warm(vl, V);
                        if (!g_hm_press_first && N)
                            hm_cand_build_idx(build, fam, cand.base, bidx,
                                              (size_t)N, (unsigned)t);
                        if (g_hm_vkill) hm_vict_list_home_touch(vl, V);
                        hm_vict_list_probe(vl, V, ticks, &P, &pc[0][0]);
                        free(vl);
                    } else {
                        char *slice = vict_pool
                            + ((size_t)ai * nsw + (size_t)si) * T * V * PAGE_SIZE
                            + (size_t)t * V * PAGE_SIZE;
                        if (g_hm_press_first && N)
                            hm_cand_build(build, fam, cand.base, (size_t)N,
                                          (unsigned)t);
                        for (int st = 0; st < MAX_STEPS && vict_arm->build[st] != ST_END; st++)
                            exec_step(vict_arm->build[st], slice, V, t, NULL, 0);
                        if (!g_hm_press_first && N)
                            hm_cand_build(build, fam, cand.base, (size_t)N,
                                          (unsigned)t);
                        if (g_hm_vkill) {
                            exec_step(ST_LOAD_HOME, slice, V, t, NULL, 0);
                            if (g_hm_vkill_flush)
                                exec_step(ST_FLUSH_HOME, slice, V, t, NULL, 0);
                        }
                        smoke_run_pass(&SMOKE_PROBE_ARM, SMOKE_CHA_SLOTS, 0,
                                       slice, V, 1, ticks, &P, &pc[0][0]);
                    }
                    tl[t] = P.cha_net[0]; th[t] = P.cha_net[1];
                    td[t] = P.cha_net[2]; tck[t] = P.cha_net[3];
                    tns[t] = host_tsc_to_ns(P.q[1]);
                    if (csv_tr)
                        fprintf(csv_tr, "%s,%s,%llu,%u,%.4f,%.4f,%.4f,%.4f,%lu\n",
                                fv[fi].name, HM_ARMS[arm].name,
                                (unsigned long long)N, t,
                                tl[t], th[t], td[t], tck[t],
                                (unsigned long)tns[t]);
                }
                double lk = med_dbl(tl, T), hh = med_dbl(th, T),
                       dd = med_dbl(td, T), ck = med_dbl(tck, T);
                const double qs[3] = { 0.10, 0.50, 0.90 };
                double qv[3];
                plat_dist_q_u64(tns, T, qs, qv, 3);
                double mis = lk - hh > 0 ? lk - hh : 0;
                int hot = -1;
                double hotsum = 0, hotv = -1e30;
                for (int i = 0; i < PLAT_CHA_MAX; i++) {
                    double h = pc[i][1];
                    if (h > 0) hotsum += h;
                    if (h > hotv) { hotv = h; hot = i; }
                }
                double share = hotsum > 0 ? hotv / hotsum : 0;
                const char *ver = "info";
                if (N == 0 && arm == HM_A_ALLOC) {
                    if (g_hm_vkill) {
                        /* inverted: the home touch MUST have killed the entry.
                         * The primary channel is HITME_HIT -> 0 while the probe
                         * still REACHES the home CHA (lookup ~1) — a hit that
                         * vanished without a lookup would prove nothing.
                         * DIR_LOOKUP only gates the --victim-kill-flush arm: a
                         * plain home touch leaves a local sharer, so the dead
                         * entry's miss is SF-forwarded and never reads the
                         * in-memory directory. */
                        int dead = (hh <= 0.15 && lk >= 0.80);
                        int dir_ok = !g_hm_vkill_flush || dd >= 0.80;
                        if (dead && dir_ok) { ver = "kill-ok"; }
                        else { ver = "kill-FAIL"; gate_ok = 0; }
                    } else if (hh >= 0.85 && dd <= 0.20) { ver = "gate-hit"; }
                    else { ver = "gate-miss"; gate_ok = 0; }
                }
                { double cklim = HM_CLKTK_LIM_V(V);
                  if (ck > cklim || ck < -cklim) contam = 1; }
                if (arm == HM_A_ALLOC) { al_hit[si] = hh; al_dir[si] = dd; }
                if (arm == HM_A_NOALLOC) { na_hit[si] = hh; na_dir[si] = dd; }
                char row[512];
                snprintf(row, sizeof row,
                         "%s,%s,%llu,%u,%u,%.4f,%.4f,%.4f,%.4f,%lu,%lu,%lu,"
                         "%d,%.4f,%s",
                         fv[fi].name, HM_ARMS[arm].name,
                         (unsigned long long)N, T, V, lk, hh, dd, mis,
                         (unsigned long)qv[1], (unsigned long)qv[0],
                         (unsigned long)qv[2], hot, share, ver);
                smoke_row(csv_sw, row);
                if (csv_pc)
                    for (int i = 0; i < PLAT_CHA_MAX; i++)
                        if (pc[i][0] != 0 || pc[i][1] != 0 || pc[i][2] != 0)
                            fprintf(csv_pc, "%s,%s,%llu,%d,%.2f,%.2f,%.2f\n",
                                    fv[fi].name, HM_ARMS[arm].name,
                                    (unsigned long long)N, i,
                                    pc[i][1], pc[i][2], pc[i][0]);
                fflush(stdout);
            }
        }

        /* ---- family verdict (§4.7) ---- */
        double al_drop = 0, al_rise = 0, na_drop = 0, na_rise = 0;
        uint64_t cross_n = 0;
        for (int s = 1; s < nsw; s++) {
            if (al_hit[0] - al_hit[s] > al_drop) al_drop = al_hit[0] - al_hit[s];
            if (al_dir[s] - al_dir[0] > al_rise) al_rise = al_dir[s] - al_dir[0];
            if (na_hit[0] - na_hit[s] > na_drop) na_drop = na_hit[0] - na_hit[s];
            if (na_dir[s] - na_dir[0] > na_rise) na_rise = na_dir[s] - na_dir[0];
            if (!cross_n && al_hit[0] - al_hit[s] >= 0.30
                         && al_dir[s] - al_dir[0] >= 0.30)
                cross_n = g_hm_sw[s];
        }
        fv[fi].al_drop = al_drop; fv[fi].al_rise = al_rise;
        fv[fi].na_drop = na_drop; fv[fi].na_rise = na_rise;
        fv[fi].n0_hit = al_hit[0]; fv[fi].n0_dir = al_dir[0];
        fv[fi].gate_ok = gate_ok; fv[fi].contam = contam;
        if (g_hm_vkill) {
            /* --victim-kill runs are a HARNESS check, not a capacity result:
             * the only question is whether a known-good kill is visible. */
            fv[fi].ver = (gate_ok && !contam) ? "positive_control_ok"
                                              : "positive_control_FAILED";
            fv[fi].cross_n = 0;
        }
        else if (contam || !gate_ok) { fv[fi].ver = "contaminated"; fv[fi].cross_n = 0; }
        else if (cross_n && na_drop >= 0.15 && na_rise >= 0.15)
            { fv[fi].ver = "generic_pressure"; fv[fi].cross_n = cross_n; }
        else if (cross_n)
            { fv[fi].ver = "crossing"; fv[fi].cross_n = cross_n; }
        else if (al_drop < 0.15 && al_rise < 0.15)
            { fv[fi].ver = "flat"; fv[fi].cross_n = 0; }
        else if (na_drop >= 0.15 && na_rise >= 0.15)
            { fv[fi].ver = "generic_pressure"; fv[fi].cross_n = 0; }
        else
            { fv[fi].ver = "partial"; fv[fi].cross_n = 0; }
        plat_report_say(g_rep, "  [%s] verdict=%s crossing_n=%llu "
                        "alloc(drop %.2f/rise %.2f) noalloc(drop %.2f/rise %.2f) "
                        "gate=%s contam=%d\n",
                        fv[fi].name, fv[fi].ver,
                        (unsigned long long)fv[fi].cross_n,
                        al_drop, al_rise, na_drop, na_rise,
                        gate_ok ? "ok" : "FAIL", contam);

        hm_buf_free(&cand);
        hm_buf_free(&vpool);
        hm_buf_free(&pool);
        free(map); free(vmap); free(bidx); free(vpage);
    }
    int dmesg1 = hm_dmesg_foreign();
    int dcontam = (dmesg0 >= 0 && dmesg1 >= 0 && dmesg1 > dmesg0);

    /* ---- summary.md + verdict.json ---- */
    if (g_out_dir) {
        char p[1024];
        snprintf(p, sizeof p, "%s/summary.md", g_out_dir);
        FILE *f = fopen(p, "w");
        if (f) {
            fprintf(f, "# HitMe size sweep summary\n\n"
                       "families=%d arms=%d sweep=%s trials=%u victims=%u "
                       "target_cha=%d\n\n", n_fams, n_arms, g_hm_sweep, T, V,
                       g_hm_target_cha);
            fprintf(f, "| family | verdict | crossing_n | alloc drop/rise | "
                       "noalloc drop/rise | N0 hit/dir | gate | contaminated |\n"
                       "|---|---|---|---|---|---|---|---|\n");
            for (int fi = 0; fi < n_fams; fi++)
                fprintf(f, "| %s | %s | %llu | %.2f/%.2f | %.2f/%.2f | "
                           "%.2f/%.2f | %s | %s |\n",
                        fv[fi].name, fv[fi].ver,
                        (unsigned long long)fv[fi].cross_n,
                        fv[fi].al_drop, fv[fi].al_rise,
                        fv[fi].na_drop, fv[fi].na_rise,
                        fv[fi].n0_hit, fv[fi].n0_dir,
                        fv[fi].gate_ok ? "ok" : "FAIL",
                        (fv[fi].contam || dcontam) ? "yes" : "no");
            if (dcontam)
                fprintf(f, "\n**contaminated**: external 0x2ff0 writers during "
                           "the run (dmesg %d -> %d)\n", dmesg0, dmesg1);
            fclose(f);
        }
        snprintf(p, sizeof p, "%s/verdict.json", g_out_dir);
        FILE *j = fopen(p, "w");
        if (j) {
            fprintf(j, "{\n  \"dmesg_foreign_before\": %d,\n"
                       "  \"dmesg_foreign_after\": %d,\n"
                       "  \"contaminated\": %s,\n  \"families\": [\n",
                    dmesg0, dmesg1, dcontam ? "true" : "false");
            for (int fi = 0; fi < n_fams; fi++) {
                fprintf(j, "    {\"family\": \"%s\", \"verdict\": \"%s\", "
                           "\"crossing_n\": %llu, \"alloc_drop\": %.4f, "
                           "\"alloc_rise\": %.4f, \"noalloc_drop\": %.4f, "
                           "\"noalloc_rise\": %.4f, \"n0_hit\": %.4f, "
                           "\"n0_dir\": %.4f, \"gate_ok\": %s, "
                           "\"contaminated\": %s}%s\n",
                        fv[fi].name, fv[fi].ver,
                        (unsigned long long)fv[fi].cross_n,
                        fv[fi].al_drop, fv[fi].al_rise,
                        fv[fi].na_drop, fv[fi].na_rise,
                        fv[fi].n0_hit, fv[fi].n0_dir,
                        fv[fi].gate_ok ? "true" : "false",
                        (fv[fi].contam || dcontam) ? "true" : "false",
                        fi + 1 < n_fams ? "," : "");
            }
            fprintf(j, "  ]\n}\n");
            fclose(j);
        }
    }
    if (csv_sw) fclose(csv_sw);
    if (csv_pc) fclose(csv_pc);
    if (csv_tr) fclose(csv_tr);
    free(ticks);
    return 0;
}

/* ---- --hitme-cand-oracle: do Stage-A candidates hold HitMe entries? ------
 * Diagnostic for the 2026-08-16 flat sweep (handoff "Recommended next step"
 * item 1). The Stage-A candidate build is PHASE-SEPARATED: it stores ALL N
 * lines from the home cpu, then loads ALL N from the requester. Past the
 * home core's private-cache reach the M copy has left the core before its
 * load arrives, the load is served by the LLC or DRAM without a core
 * RspFwd*, and per Table 2-86 no HitMe entry allocates — the sweep's
 * "pressure" would then cap near the core cache size no matter what N says.
 * This mode builds N candidates through the SAME code path as Stage A
 * (hm_cand_build, alloc_fwd arm), silently evicts the requester (else the
 * probe hits the requester's own copy and never reaches the home CHA), and
 * probes three 64-line samples of the candidates themselves — head, mid and
 * tail of the build order — with the validated oracle:
 *   entry present -> hit ~= 1/op, dir ~= 0/op
 *   entry absent  -> hit ~= 0/op, dir ~= 1/op
 * head~=0 with tail~=1 convicts the build order; all-positions~=1 acquits
 * the build and points at the replacement policy (victims allocated first,
 * new allocations dropped when full).
 * Two probe traps handled here: the probe DEALLOCATES every entry it hits
 * (Table 2-86), so each trial rebuilds all N candidates; and the probe's
 * PTE-prewalk helper line (+2048 B, hm_vict_list_probe) IS another candidate
 * for the dense stride families — h = 2048/(stride*64) indices away — so the
 * sample step is bumped off any divisor of h to keep the helper off the
 * sampled indices. */
static int run_hitme_cand_oracle(void)
{
    enum { OR_S = 64, OR_G = 3 };   /* sample lines per group; groups */
    static const char *const GNAME[OR_G] = { "head", "mid", "tail" };
    int fams[HM_F_N];
    int n_fams = hm_pick_fams(fams);
    int nsw = hm_parse_u64_list(g_hm_sweep, g_hm_sw, HM_MAX_SWEEP, "--sweep");
    if (n_fams <= 0 || nsw <= 0) return 1;
    unsigned T = (unsigned)g_hm_trials;
    if (T < 1 || T > HM_MAX_TRIALS) {
        fprintf(stderr, "1 <= --trials <= %d\n", HM_MAX_TRIALS);
        return 1;
    }
    FILE *csv = smoke_csv_open("hitme_cand_oracle.csv");
    static const char HDR[] =
        "family,N,group,trials,lookup_med_per_op,hit_med_per_op,"
        "dir_med_per_op,miss_derived_med_per_op,lat_med_ns,verdict";
    plat_report_csv_header(g_rep, HDR);
    if (csv)
        fprintf(csv, "family,N,group,trial,lookup_per_op,hit_per_op,"
                     "dir_per_op,clktk_per_op,lat_med_ns\n");
    uint64_t *ticks = malloc(OR_S * sizeof *ticks);
    char **vl = malloc(OR_S * sizeof *vl);
    if (!ticks || !vl) { free(ticks); free(vl); return 1; }
    int dmesg0 = hm_dmesg_foreign();
    plat_report_say(g_rep, "\n==== --hitme-cand-oracle: %d family(ies) x %d "
                    "sweep point(s), %d x %u-line samples x %u trials ====\n",
                    n_fams, nsw, OR_G, (unsigned)OR_S, T);
    for (int fi = 0; fi < n_fams; fi++) {
        int fam = fams[fi];
        uint64_t maxN = 0;
        for (int s = 0; s < nsw; s++)
            if (g_hm_sw[s] > maxN) maxN = g_hm_sw[s];
        hm_buf_t cand;
        hm_buf_alloc(&cand, fam, (size_t)maxN, g_node);
        if (!cand.raw) { fprintf(stderr, "candidate buffer failed\n");
                         free(ticks); free(vl); return 1; }
        hm_buf_init(&cand, fam, (size_t)maxN);
        for (int si = 0; si < nsw; si++) {
            uint64_t N = g_hm_sw[si];
            if (N < OR_G * OR_S) {
                plat_report_say(g_rep, "  [%s] N=%llu < %d, skipped\n",
                                HM_FAMS[fam].name, (unsigned long long)N,
                                OR_G * OR_S);
                continue;
            }
            size_t step = (size_t)N / (OR_G * OR_S);
            if (!step) step = 1;
            size_t h = HM_FAMS[fam].stride
                ? 2048 / ((size_t)HM_FAMS[fam].stride * LINE_SIZE) : 0;
            while (h && step > 1 && h % step == 0) step--;
            size_t start[OR_G] = { 0, (size_t)N / 2 - (OR_S / 2) * step,
                                   (size_t)N - OR_S * step };
            double gl[OR_G][HM_MAX_TRIALS], gh[OR_G][HM_MAX_TRIALS],
                   gd[OR_G][HM_MAX_TRIALS], gn[OR_G][HM_MAX_TRIALS];
            for (unsigned t = 0; t < T; t++) {
                hm_cand_build(HM_ARMS[HM_A_ALLOC].build, fam, cand.base,
                              (size_t)N, t);
                hm_step_idx(ST_EVICT_REQ, fam, cand.base, NULL, 0, t);
                if (g_hm_home_evict)
                    hm_step_idx(ST_EVICT_HOME, fam, cand.base, NULL, 0, t);
                for (int g = 0; g < OR_G; g++) {
                    for (unsigned j = 0; j < OR_S; j++)
                        vl[j] = hm_fam_line(cand.base, fam,
                                            start[g] + (size_t)j * step);
                    smoke_pass_t P;
                    memset(&P, 0, sizeof P);
                    hm_vict_list_probe(vl, OR_S, ticks, &P, NULL);
                    gl[g][t] = P.cha_net[0]; gh[g][t] = P.cha_net[1];
                    gd[g][t] = P.cha_net[2];
                    gn[g][t] = (double)host_tsc_to_ns(P.q[1]);
                    if (csv)
                        fprintf(csv, "%s,%llu,%s,%u,%.4f,%.4f,%.4f,%.4f,%lu\n",
                                HM_FAMS[fam].name, (unsigned long long)N,
                                GNAME[g], t, gl[g][t], gh[g][t], gd[g][t],
                                P.cha_net[3], (unsigned long)gn[g][t]);
                }
            }
            for (int g = 0; g < OR_G; g++) {
                double lk = med_dbl(gl[g], T), hh = med_dbl(gh[g], T),
                       dd = med_dbl(gd[g], T), ns = med_dbl(gn[g], T);
                double mis = lk - hh > 0 ? lk - hh : 0;
                const char *ver = (hh >= 0.85 && dd <= 0.20) ? "present"
                                : (hh <= 0.15 && dd >= 0.80) ? "absent"
                                : "mixed";
                char row[256];
                snprintf(row, sizeof row,
                         "%s,%llu,%s,%u,%.4f,%.4f,%.4f,%.4f,%lu,%s",
                         HM_FAMS[fam].name, (unsigned long long)N, GNAME[g],
                         T, lk, hh, dd, mis, (unsigned long)ns, ver);
                smoke_row(NULL, row);   /* summary -> result.csv only */
            }
        }
        hm_buf_free(&cand);
    }
    int dmesg1 = hm_dmesg_foreign();
    if (dmesg0 >= 0 && dmesg1 > dmesg0)
        plat_report_say(g_rep, "[cand-oracle] CONTAMINATED: external 0x2ff0 "
                        "writers during the run (dmesg %d -> %d)\n",
                        dmesg0, dmesg1);
    if (csv) fclose(csv);
    free(ticks); free(vl);
    return 0;
}

/* ---- Stage C: conflict shrink / apparent ways ---- */
static uint64_t hm_rng = UINT64_C(0x9E3779B97F4A7C15);
static uint64_t hm_rand(void)
{
    uint64_t x = hm_rng;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return hm_rng = x;
}
static void hm_shuffle(size_t *a, size_t n)
{
    for (size_t i = n; i > 1; i--) {
        size_t j = (size_t)(hm_rand() % i);
        size_t t = a[i - 1]; a[i - 1] = a[j]; a[j] = t;
    }
}
/* one way test: warm victims, warm the group, probe; evicted = hit<=0.5 &&
 * dir>=0.5 (§6.1). g is the group's candidate indices into cand (family
 * layout); candidates and victims come from separate pools. */
static int hm_way_test(const size_t *g, int ng, int fam, char *cand,
                       char **vlist, unsigned V, uint64_t *ticks,
                       const step_t *build, double *hit, double *dir,
                       FILE *csv_att, const char *stage, int row)
{
    hm_vict_list_warm(vlist, V);
    hm_cand_build_idx(build, fam, cand, g, (size_t)ng, (unsigned)row);
    smoke_pass_t P;
    memset(&P, 0, sizeof P);
    hm_vict_list_probe(vlist, V, ticks, &P, NULL);
    *hit = P.cha_med[1]; *dir = P.cha_med[2];
    int ev = (*hit <= 0.50 && *dir >= 0.50);
    if (csv_att)
        fprintf(csv_att, "%s,%d,%d,%.4f,%.4f,%d\n",
                stage, ng, row, *hit, *dir, ev);
    return ev;
}

static int run_hitme_ways(void)
{
    int fams[HM_F_N];
    int n_fams = hm_pick_fams(fams);
    if (n_fams != 1) {
        fprintf(stderr, "--hitme-ways takes exactly one --family\n");
        return 1;
    }
    if (g_hm_target_cha < 0) {
        fprintf(stderr, "--hitme-ways needs --target-cha >= 0 (Stage B)\n");
        return 1;
    }
    int fam = fams[0];
    unsigned V = (unsigned)g_hm_victims;
    if (V < 1) { fprintf(stderr, "--victims >= 1\n"); return 1; }
    size_t plines = (size_t)g_hm_pool_lines;
    if (plines < 1) { fprintf(stderr, "--pool-lines >= 1\n"); return 1; }
    uint64_t cap0 = g_hm_crossing_n ? (uint64_t)g_hm_crossing_n : 65536;

    /* ---- Stage B: calibrate candidate pool + victim page pool ---- */
    hm_buf_t cpool, vpool;
    memset(&cpool, 0, sizeof cpool); memset(&vpool, 0, sizeof vpool);
    int *map = calloc(plines, sizeof(int));
    int *vmap = calloc(plines, sizeof(int));
    hm_buf_alloc(&cpool, fam, plines, g_node);
    if (!cpool.raw || !map) { fprintf(stderr, "pool alloc failed\n"); return 1; }
    hm_buf_init(&cpool, fam, plines);
    plat_report_say(g_rep, "  [%s] calibrating %zu candidate lines (CHA %d)...\n",
                    HM_FAMS[fam].name, plines, g_hm_target_cha);
    hm_calibrate(fam, cpool.base, plines, map);
    hm_buf_alloc(&vpool, HM_F_LINEAR_4K, plines, g_node);
    if (!vpool.raw || !vmap) { fprintf(stderr, "vpool alloc failed\n"); return 1; }
    hm_buf_init(&vpool, HM_F_LINEAR_4K, plines);
    hm_calibrate(HM_F_LINEAR_4K, vpool.base, plines, vmap);

    size_t *bidx = malloc(plines * sizeof(size_t));
    size_t *vpage = malloc(plines * sizeof(size_t));
    size_t n_bk = 0, n_vp = 0;
    for (size_t k = 0; k < plines; k++) {
        if (map[k] == g_hm_target_cha) bidx[n_bk++] = k;
        if (vmap[k] == g_hm_target_cha) vpage[n_vp++] = k;
    }
    if (n_bk < (size_t)cap0) {
        fprintf(stderr, "candidate bucket %zu < cap %llu — enlarge --pool-lines\n",
                n_bk, (unsigned long long)cap0);
        return 1;
    }
    if (n_vp < V) {
        fprintf(stderr, "victim bucket %zu < V=%u — enlarge --pool-lines\n",
                n_vp, V);
        return 1;
    }
    /* formal fresh pool (§5.2) */
    hm_buf_t cand;
    memset(&cand, 0, sizeof cand);
    hm_buf_alloc(&cand, fam, plines, g_node);
    if (!cand.raw) { fprintf(stderr, "formal pool failed\n"); return 1; }
    hm_buf_init(&cand, fam, plines);

    /* victim lists: one line per page, rotated across tests (addresses may be
     * reused — each test re-warms them, which is the fresh state) */
    char **vlist = malloc((size_t)V * sizeof(char *));
    uint64_t *ticks = malloc((size_t)V * sizeof(uint64_t));
    FILE *csv_tgt = smoke_csv_open("hitme_way_targets.csv");
    FILE *csv_att = smoke_csv_open("hitme_way_attempts.csv");
    FILE *csv_fin = smoke_csv_open("hitme_way_final.csv");
    if (csv_tgt)
        fprintf(csv_tgt, "family,line_index,page_index,offset,home_cha,"
                "hit_count,dir_count\n");
    if (csv_tgt)
        for (size_t k = 0; k < plines; k += (plines / 1024) + 1)
            fprintf(csv_tgt, "%s,%zu,%zu,%d,%d,0,0\n", HM_FAMS[fam].name,
                    k, k, (int)(k & 31) * 128, map[k]);
    if (csv_att)
        fprintf(csv_att, "stage,group_size,row,hit,dir,evicted\n");

    int dmesg0 = hm_dmesg_foreign();
    int ntests = 0;
    uint64_t K_first = 0;
    int ntest_miss = 0;   /* victim-list reuse: any L1-resolved probe */
    /* ---- §6.1 initial group search ---- */
    for (uint64_t K = 64; K <= cap0 && K <= (uint64_t)n_bk && !K_first; K *= 2) {
        for (unsigned i = 0; i < V; i++)
            vlist[i] = hm_fam_line(vpool.base, HM_F_LINEAR_4K,
                                   vpage[((size_t)ntests * V + i) % n_vp]);
        double h, d;
        int ev = hm_way_test(bidx, (int)K, fam, cand.base, vlist, V, ticks,
                             HM_ARMS[HM_A_ALLOC].build, &h, &d, csv_att,
                             "search", (int)K);
        plat_report_say(g_rep, "  search K=%-8llu hit=%.3f dir=%.3f %s\n",
                        (unsigned long long)K, h, d, ev ? "EVICT" : "keep");
        if (ev) K_first = K;
        ntests++;
        if (h < 0.05 && d < 0.05) ntest_miss++;
    }
    const char *ver;
    int final_n = 0;
    if (!K_first) {
        ver = "candidate_construction_failed";
        final_n = 0;
        plat_report_say(g_rep, "  no evicting group up to cap %llu\n",
                        (unsigned long long)cap0);
    } else if (K_first > HM_SHRINK_CAP) {
        ver = "aggregate_capacity";
        final_n = (int)K_first;
        plat_report_say(g_rep, "  first evicting K=%llu > shrink cap %d\n",
                        (unsigned long long)K_first, HM_SHRINK_CAP);
    } else {
        /* ---- §6.2 randomized (seeded, deterministic) shrink ---- */
        size_t G[HM_SHRINK_CAP];
        int ng = (int)K_first;
        for (int i = 0; i < ng; i++) G[i] = bidx[i];
        hm_shuffle(G, (size_t)ng);
        plat_report_say(g_rep, "  shrink: |G|=%d\n", ng);
        while (ng > 1 && ntests < HM_MAX_TESTS) {
            int half = ng / 2;
            int progress = 0;
            for (unsigned i = 0; i < V; i++)
                vlist[i] = hm_fam_line(vpool.base, HM_F_LINEAR_4K,
                                       vpage[((size_t)ntests * V + i) % n_vp]);
            double h, d;
            if (hm_way_test(G, half, fam, cand.base, vlist, V, ticks,
                            HM_ARMS[HM_A_ALLOC].build, &h, &d, csv_att,
                            "shrink-half", half)) {
                ng = half; progress = 1;
                plat_report_say(g_rep, "    half(0..%d) evicts -> |G|=%d\n",
                                half, ng);
            } else {
                ntests++;
                for (unsigned i = 0; i < V; i++)
                    vlist[i] = hm_fam_line(vpool.base, HM_F_LINEAR_4K,
                                           vpage[((size_t)ntests * V + i) % n_vp]);
                if (hm_way_test(G + half, ng - half, fam, cand.base, vlist, V,
                                ticks, HM_ARMS[HM_A_ALLOC].build, &h, &d,
                                csv_att, "shrink-half", ng - half)) {
                    ng = ng - half; progress = 1;
                    plat_report_say(g_rep, "    half(%d..%d) evicts -> |G|=%d\n",
                                    half, ng + half - 1, ng);
                }
            }
            ntests++;
            if (progress) continue;
            /* single-remove: drop any x whose absence still evicts */
            int removed = 0;
            for (int i = 0; i < ng && ntests < HM_MAX_TESTS; i++) {
                size_t x = G[i];
                G[i] = G[ng - 1];                     /* G' = G - {x} */
                for (unsigned j = 0; j < V; j++)
                    vlist[j] = hm_fam_line(vpool.base, HM_F_LINEAR_4K,
                                           vpage[((size_t)ntests * V + j) % n_vp]);
                if (hm_way_test(G, ng - 1, fam, cand.base, vlist, V, ticks,
                                HM_ARMS[HM_A_ALLOC].build, &h, &d, csv_att,
                                "single-remove", ng - 1)) {
                    ng--; removed = 1;
                    plat_report_say(g_rep, "    G-{x%d} evicts -> |G|=%d\n",
                                    (int)x, ng);
                } else {
                    G[i] = x;                         /* put it back */
                }
                ntests++;
            }
            if (!removed) break;                      /* minimal-ish */
        }
        final_n = ng;

        /* ---- §6.3 final verification ---- */
        double eh, ed, gh, gd, nh, nd, jh, jd;
        int ev_empty, ev_G, ev_noalloc, ev_junk, n_nonevict = 0, n_samp = 0;
        for (unsigned i = 0; i < V; i++)
            vlist[i] = hm_fam_line(vpool.base, HM_F_LINEAR_4K,
                                   vpage[((size_t)ntests * V + i) % n_vp]);
        hm_vict_list_warm(vlist, V);
        { smoke_pass_t P; memset(&P, 0, sizeof P);
          hm_vict_list_probe(vlist, V, ticks, &P, NULL);
          eh = P.cha_med[1]; ed = P.cha_med[2]; }
        ev_empty = (eh <= 0.50 && ed >= 0.50);
        ntests++;
        ev_G = hm_way_test(G, ng, fam, cand.base, vlist, V, ticks,
                           HM_ARMS[HM_A_ALLOC].build, &gh, &gd, csv_att,
                           "final-G", ng); ntests++;
        ev_noalloc = 0;
        { double nh2, nd2;
          ev_noalloc = hm_way_test(G, ng, fam, cand.base, vlist, V, ticks,
                                   HM_ARMS[HM_A_NOALLOC].build, &nh2, &nd2,
                                   csv_att, "final-noalloc", ng);
          nh = nh2; nd = nd2; ntests++; }
        int nsamp = ng < 8 ? ng : 8;
        for (int i = 0; i < nsamp && ntests < HM_MAX_TESTS; i++) {
            size_t x = G[i];
            G[i] = G[ng - 1];
            double h2, d2;
            int ev = hm_way_test(G, ng - 1, fam, cand.base, vlist, V, ticks,
                                 HM_ARMS[HM_A_ALLOC].build, &h2, &d2,
                                 csv_att, "final-Gminusx", ng - 1);
            G[i] = x;
            if (!ev) n_nonevict++;
            n_samp++;
            ntests++;
        }
        /* G+junk: append up to 64 more bucket lines outside G */
        size_t junk[HM_SHRINK_CAP + 64];
        int nj = ng;
        memcpy(junk, G, (size_t)ng * sizeof(size_t));
        for (size_t k = 0; k < n_bk && nj < ng + 64; k++) {
            int in = 0;
            for (int i = 0; i < ng; i++) if (G[i] == bidx[k]) { in = 1; break; }
            if (!in) junk[nj++] = bidx[k];
        }
        ev_junk = hm_way_test(junk, nj, fam, cand.base, vlist, V, ticks,
                              HM_ARMS[HM_A_ALLOC].build, &jh, &jd,
                              csv_att, "final-Gplusjunk", nj); ntests++;

        uint64_t cap = (K_first / 4 < 65536) ? K_first / 4 : 65536;
        if (ev_noalloc) ver = "generic_pressure";
        else if (!(eh >= 0.85 && ed <= 0.20)) ver = "empty_noisy";
        else if (!ev_G) ver = "candidate_construction_failed";
        else if ((uint64_t)ng >= cap) ver = "aggregate_capacity";
        else ver = "ok";
        if (csv_fin)
            fprintf(csv_fin, "test,hit,dir,evicted\n"
                    "empty,%.4f,%.4f,%d\nG,%.4f,%.4f,%d\n"
                    "noalloc_control,%.4f,%.4f,%d\nGplusjunk,%.4f,%.4f,%d\n"
                    "Gminusx_samples,%d,%d,%d\n",
                    eh, ed, ev_empty, gh, gd, ev_G, nh, nd, ev_noalloc,
                    jh, jd, ev_junk, n_samp, n_nonevict, n_samp - n_nonevict);
        plat_report_say(g_rep, "  verify: empty(hit %.2f dir %.2f) G(%s) "
                        "noalloc(%s) junk(%s) G-{x}: %d/%d still evict\n",
                        eh, ed, ev_G ? "evict" : "no",
                        ev_noalloc ? "EVICT" : "no",
                        ev_junk ? "evict" : "no", n_samp - n_nonevict, n_samp);
    }

    int dmesg1 = hm_dmesg_foreign();
    if (dmesg0 >= 0 && dmesg1 >= 0 && dmesg1 > dmesg0)
        ver = "contaminated";
    plat_report_say(g_rep, "  ways verdict: %s (final_n=%d, first_evicting_K=%llu, "
                    "tests=%d, L1-resolved probes=%d)\n",
                    ver, final_n, (unsigned long long)K_first, ntests,
                    ntest_miss);

    if (g_out_dir) {
        char p[1024];
        snprintf(p, sizeof p, "%s/summary.md", g_out_dir);
        FILE *f = fopen(p, "w");
        if (f) {
            fprintf(f, "# HitMe ways summary\n\n"
                       "family=%s target_cha=%d pool_lines=%zu cap=%llu "
                       "victims=%u\n\nverdict=%s final_n=%d "
                       "first_evicting_K=%llu tests=%d l1_resolved_probes=%d\n",
                    HM_FAMS[fam].name, g_hm_target_cha, plines,
                    (unsigned long long)cap0, V,
                    ver, final_n, (unsigned long long)K_first, ntests,
                    ntest_miss);
            fclose(f);
        }
        snprintf(p, sizeof p, "%s/verdict.json", g_out_dir);
        FILE *j = fopen(p, "w");
        if (j) {
            fprintf(j, "{\"family\": \"%s\", \"target_cha\": %d, "
                       "\"verdict\": \"%s\", \"final_n\": %d, "
                       "\"first_evicting_K\": %llu, \"tests\": %d, "
                       "\"contaminated\": %s}\n",
                    HM_FAMS[fam].name, g_hm_target_cha, ver, final_n,
                    (unsigned long long)K_first, ntests,
                    (!strcmp(ver, "contaminated")) ? "true" : "false");
            fclose(j);
        }
    }
    if (csv_tgt) fclose(csv_tgt);
    if (csv_att) fclose(csv_att);
    if (csv_fin) fclose(csv_fin);
    free(vlist); free(ticks);
    hm_buf_free(&cand); hm_buf_free(&vpool); hm_buf_free(&cpool);
    free(map); free(vmap); free(bidx); free(vpage);
    return 0;
}

/* ============ Stage D: same (CHA,set) HitMe reduction (--hitme-setxways) ===
 * Spec: doc/specs/done/2026-08-22-hitme-setxways-reduction-ds.zh.md.
 *
 * WHAT CHANGES vs --hitme-ways. The old Stage C bucketed candidates by home
 * CHA only, so pressure still spread over ~2048 sets and no small conflict
 * group could ever form. Here every candidate shares BOTH the home CHA and
 * the verified PA[16:6] set with the victim, which is what raises the
 * congruence density from ~1/32768 to 1. Two additions the spec makes
 * mandatory:
 *   - the candidate build runs inside its own PMON window (the BUILD-WINDOW
 *     CHA WITNESS), so a row whose construction did not actually exercise
 *     target_cha is thrown out even when the victim probe says "evicted";
 *   - the group is flushed AND home-killed before every trial, so a shrink
 *     step cannot inherit HitMe entries the previous, larger group left
 *     behind (the leftover-accumulation trap that faked N=1 in the
 *     sf-conflict-ways campaign).
 *
 * PMON cannot see a set index. The set half of the invariant is carried by
 * the measured PA map plus the two wrong-target controls; never write that
 * PMON verified a set.
 */

#define SX_GIB        (1024ULL * 1024 * 1024)
#define SX_MAX_BUCKET 4096
#define SX_MAX_LADDER 32
#define SX_MAX_REPS   64
#define SX_MAX_VICT   32

/* the build-window witness slots. Slot 0/1 are the two gate candidates the
 * spec names; 2/3 are the optional supporting slots, always programmed so the
 * per-CHA CSV can show whether a failed gate was spread, a dead event, or
 * ambient. */
enum { SX_W_TOR = 0, SX_W_REQ, SX_W_HITL, SX_W_DIR };
static const slot_t SX_WIT_SLOTS[NUM_SLOTS] = {
    { "tor_ins_ia", CHA_EV_TOR_INSERTS,  TOR_UMASK_IA,
      (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
    { "req_reads",  CHA_EV_REQUESTS,     REQUESTS_PMON_UMASK_READS, 0 },
    { "hitme_lkup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY,       0 },
    { "dir_lkup",   CHA_EV_DIR_LOOKUP,   0x03,                      0 },
};
static const char *SX_WIT_NAME[NUM_SLOTS] = { "tor_ins_ia", "req_reads",
                                              "hitme_lkup", "dir_lkup" };
/* --witness-dir-update (2026-08-25, HitMe write-through question): slot 2
 * carries DIR_UPDATE.ANY instead of HITME_LOOKUP, so the build window
 * counts the directory WRITES the K candidate forwards cause at the target
 * slice. Within one K, trials that evicted the victim vs trials that did
 * not are a paired comparison: a write-back HitMe would add one write on
 * the evicted trials, a write-through one adds none. Slots 0/1/3 unchanged,
 * so the build gate (slot 0/1) is the same as every earlier ladder. */
static const slot_t SX_WIT_SLOTS_DU[NUM_SLOTS] = {
    { "tor_ins_ia", CHA_EV_TOR_INSERTS,  TOR_UMASK_IA,
      (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
    { "req_reads",  CHA_EV_REQUESTS,     REQUESTS_PMON_UMASK_READS, 0 },
    { "dir_upd_any",CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_ANY,         0 },
    { "dir_lkup",   CHA_EV_DIR_LOOKUP,   0x03,                      0 },
};
static const char *SX_WIT_NAME_DU[NUM_SLOTS] = { "tor_ins_ia", "req_reads",
                                                 "dir_upd_any", "dir_lkup" };

typedef struct {
    int64_t d[PLAT_CHA_MAX][NUM_SLOTS];  /* home-package per-CHA deltas */
    int64_t tgt, run_delta, pkg_sum, sync_delta;
    int     run_cha;
    double  share;        /* spec share, minus the harness' own sync slice */
    double  share_raw;    /* spec 4.3 verbatim: every slice in the package */
    double  yield;        /* target_cha delta / K -- one insert per line     */
    long    handoffs;
    int     pass;
    int     ran;                          /* 0 = K==0, nothing was built */
} sx_wit_t;

typedef struct {
    double   lookup, hit, dir, clktk, lat_ns;
    double   snp;       /* v2 slot 3: SNOOPS_SENT.ALL per op (0 in v1)     */
    double   lookup_pkg, hit_pkg, dir_pkg;   /* home-package sums: diagnostic */
    sx_wit_t w;
    int      evicted;   /* spec §2: hit <= 0.50 AND dir >= 0.50            */
    int      dead;      /* diagnostic: hit <= 0.50 AND lookup >= 0.50      */
    int      valid;     /* the probe reached the home CHA and the window
                         * clockticks are sane                             */
} sx_tr_t;

/* ---- the two-core candidate builder ------------------------------------
 * WHY NOT hm_cand_build_idx(). That builder alternates cores with
 * plat_cpu_pin(), which costs two CROSS-SOCKET THREAD MIGRATIONS per chunk.
 * At the 2048-line chunk Stage A/C use that is 1 migration per 1024 lines and
 * nobody noticed. Here every candidate shares PA[16:6], so the chunk has to
 * stay under the home core's per-SET private ways (L1d 12, L2 16) or the M
 * copy is gone before the requester's load arrives -- and a chunk of 8 means
 * a migration every 4 lines. Measured 2026-08-22 (log/hitme_setxways/smoke1):
 * a K=64 build window carried ~400 TOR_INSERTS.IA on EVERY home-package CHA,
 * ~12800 in total against the ~64 the build itself owes, so the witness read
 * target_cha_share ~0.05 and every row failed the gate. That ambient is not
 * only a witness problem: thousands of stray remote reads inside the build is
 * exactly the "reads without RspFwdI*" flow Table 2-86 deallocates HitMe
 * entries on, i.e. it attacks the thing being measured.
 *
 * So: two threads, each PINNED AND RAMPED ONCE for the whole run, and a
 * ticket handoff between them. Step t of the build is owned by exactly one
 * side, so a plain volatile counter is the whole synchronisation -- the other
 * side spins until the ticket points at a step it owns. No migration ever
 * happens inside a counted window.
 *
 * The handoff line itself is cross-socket traffic and DOES reach a CHA. It is
 * removed by the witness' idle window, which replays the identical ticket
 * sequence with the memory ops switched off (job->dry): the handoff count is
 * matched exactly, so it cancels, and what survives the subtraction is the
 * build's own requests. That is the same WORK-IDLE discipline every other
 * window in this file uses, matched on handoffs instead of on duration
 * because handoffs, not time, are what this window's ambient scales with. */
typedef struct {
    /* The ticket lives on a line the caller CHOOSES, not in this struct: its
     * cross-socket ping-pong is real coherence traffic and it lands on a real
     * CHA. Left in .bss it landed on cha15 and put exactly one TOR insert per
     * handoff there -- 64 of them against a 258-line signal at K=256, which is
     * the whole reason target_cha_share read 0.79 instead of ~1.0 (measured
     * log/hitme_setxways/smoke5). Pinning it to a known, non-target slice
     * turns an unattributed spread into a named, counted instrument cost. */
    volatile long *tickp;
    long          total;
    char         *base;
    const size_t *ids;
    size_t        K;
    int           chunk;
    step_t        steps[MAX_STEPS];
    int           nsteps;
    unsigned      rd;
    int           dry;         /* 1 = ticket dance only (the idle window) */
    volatile int  gen;         /* bumped by the home side to launch a job */
    volatile int  done;        /* echoed by the worker when it is out     */
    volatile int  ready, quit;
} sx_job_t;

static sx_job_t        g_sx_job;
static pthread_t       g_sx_thr;

/* ---- --hitme-setcount's three hooks into the shared trial ---------------
 * Design spec: doc/specs/2026-08-22-hitme-set-count-ds.zh.md sections 3.3,
 * 3.4 and 8. All three are ZERO for every other mode, and every expression
 * that reads them below reduces to the setxways/maskscan code path byte for
 * byte while they are -- the same discipline g_rm_ctx and g_sx_csv_ctx keep.
 *
 *   .cand_base   phase C: the candidates live in a DIFFERENT 1 GiB window
 *                (or in the 2 MiB page pool) from the victim, so the build's
 *                base pointer is not the trial's.
 *   .pre_*       phase B: the victim's OWN set is filled first, at chunk 8,
 *                and the other 2047 sets after it at chunk 2048. The two
 *                builds must sit inside ONE witness window or the shutter
 *                would open twice around one construction and the idle
 *                subtraction would not match.
 *   .reset[]     phase C: the reset set spans two windows, so it cannot be
 *                one (base, ids) pair.
 *
 * WHY pre_* AND NOT TWO CALLS TO sx_build_witnessed(). The witness is a
 * WORK-IDLE pair matched on HANDOFF COUNT. Two windows would each subtract
 * their own idle, which is fine, but the GATE reads one target_cha delta
 * against one K -- and phase B's whole claim is about the two builds
 * TOGETHER (2047 x fill_k + own_k lines landing on one slice). Splitting
 * them would gate on each half and never on the thing being measured. */
typedef struct { char *base; const size_t *ids; size_t n; } sc_grp_t;
#define SC_MAX_GRP 8
static struct {
    char         *cand_base;
    char         *pre_base;
    const size_t *pre_ids;
    size_t        pre_k;
    int           pre_chunk;
    sc_grp_t      reset[SC_MAX_GRP];
    int           nreset;
} g_sc_ctx;
/* v2 never launches an sx job, but g_sx_job.tickp must still point somewhere
 * real -- sx_cand_build() writes through it unconditionally. */
static volatile long   sx_tick_unused;
/* The worker BLOCKS between jobs. It must not spin: it is pinned to the same
 * core the victim probe measures on, and an idle spinner there turned the
 * probe's one-load window into lookup 7-28/op of ambient (measured
 * log/hitme_setxways/smoke2). Inside a job it spins, which is free -- the
 * home side is on the other socket then. */
static pthread_mutex_t g_sx_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_sx_cv = PTHREAD_COND_INITIALIZER;

static int sx_step_is_req(step_t st)
{
    return st == ST_LOAD_REQ || st == ST_STORE_REQ || st == ST_PFW_REQ
        || st == ST_EVICT_REQ || st == ST_THRASH_REQ;
}

/* hm_step_idx() without the plat_cpu_pin(): the caller is already parked on
 * the right core and must stay there. */
static void sx_do_step(step_t st, char *base, const size_t *ids, size_t n,
                       unsigned rd)
{
    host_op_result_t r;
    /* THE GUARD, not a formality (ds 2026-08-22-hitme-remote-m-oracle section
     * 9.1). This switch used to end in `default: break`, so a build sequence
     * naming a step it did not implement was SILENTLY DROPPED -- and a
     * candidate build that builds nothing produces a K ladder that never
     * evicts, i.e. a plausible-looking flat negative result that no gate in
     * this file would catch. v2's whole candidate build is one ST_STORE_REQ,
     * which is exactly the case that used to fall through. hb_step_twocore()
     * is the same contract in a form tests/unit/hitme_steps_test.c can check
     * without the rig; the two halves cross-check each other's drift. */
    if (!hb_step_twocore(st)) {
        fprintf(stderr, "sx_do_step: step %s (%d) is not implemented by the "
                "two-core builder -- a silently dropped build step produces "
                "a plausible-looking flat result (ds 2026-08-22-hitme-"
                "remote-m-oracle section 9.1)\n", hb_step_name(st), (int)st);
        abort();
    }
    switch (st) {
    case ST_STORE_HOME:
        for (size_t i = 0; i < n; i++)
            host_store_cacheable((volatile uint64_t *)(base + ids[i] * LINE_SIZE),
                                 (uint64_t)rd << 32 | (i + 1), &r);
        break;
    /* v2 (spec section 8.1): the requester-side store. Same shape as
     * ST_STORE_HOME -- the CORE it runs on is what makes it remote, and the
     * two-core builder has already parked the caller there. */
    case ST_STORE_REQ:
        for (size_t i = 0; i < n; i++)
            host_store_cacheable((volatile uint64_t *)(base + ids[i] * LINE_SIZE),
                                 (uint64_t)rd << 32 | (i + 1), &r);
        break;
    case ST_LOAD_REQ:
    case ST_LOAD_HOME:
        for (size_t i = 0; i < n; i++)
            host_load_cacheable((volatile uint64_t *)(base + ids[i] * LINE_SIZE), &r);
        break;
    case ST_FLUSH_HOME:
        for (size_t i = 0; i < n; i++)
            _mm_clflush((void *)(base + ids[i] * LINE_SIZE));
        break;
    case ST_EVICT_REQ:
        evict_hard(g_evict_buf[plat_cpu_pkg(g_req_cpu)], g_evict_bytes);
        break;
    case ST_EVICT_HOME:
        evict_hard(g_evict_buf[g_home_pkg], g_evict_bytes);
        break;
    case ST_END:
        break;
    default:
        /* unreachable: hb_step_twocore() gated it above. Kept so that adding
         * a step to the predicate without adding a case here still fails
         * loudly on the first trial instead of building nothing. */
        fprintf(stderr, "sx_do_step: step %s (%d) passed hb_step_twocore() "
                "but has no case here -- the two halves of the contract have "
                "drifted\n", hb_step_name(st), (int)st);
        abort();
    }
    _mm_mfence();
}

static void sx_run_side(sx_job_t *J, int side)
{
    for (;;) {
        long t = *J->tickp;
        if (t >= J->total) return;
        step_t st = J->steps[t % J->nsteps];
        if (sx_step_is_req(st) != side) { _mm_pause(); continue; }
        size_t o = (size_t)(t / J->nsteps) * (size_t)J->chunk;
        size_t c = J->K - o < (size_t)J->chunk ? J->K - o : (size_t)J->chunk;
        if (!J->dry) sx_do_step(st, J->base, J->ids + o, c, J->rd);
        _mm_mfence();
        *J->tickp = t + 1;
    }
}

/* The worker owns the REQUESTER side and the main thread the home side.
 * The choice is about where the wake-up lands: launching a job costs one futex
 * wake plus the scheduler work to run the woken thread, and that work happens
 * on the woken thread's core. Put the worker on the home socket and ~90-100
 * stray home-package TOR inserts appear in every build window, which the
 * matched idle window does NOT cancel (the two wakes do different amounts of
 * work) -- target_cha_share fell from 0.97 to 0.09, measured smoke4 vs smoke3.
 * On the requester socket that cost is simply not in the home package. */
static void *sx_worker(void *p)
{
    sx_job_t *J = (sx_job_t *)p;
    plat_cpu_pin(g_req_cpu);
    (void)plat_cpu_ramp();
    int seen = 0;
    pthread_mutex_lock(&g_sx_mx);
    J->ready = 1;
    pthread_cond_broadcast(&g_sx_cv);
    for (;;) {
        while (J->gen == seen && !J->quit)
            pthread_cond_wait(&g_sx_cv, &g_sx_mx);
        if (J->quit) break;
        seen = J->gen;
        pthread_mutex_unlock(&g_sx_mx);
        sx_run_side(J, 1);            /* requester side */
        pthread_mutex_lock(&g_sx_mx);
        J->done = seen;
        pthread_cond_broadcast(&g_sx_cv);
    }
    pthread_mutex_unlock(&g_sx_mx);
    return NULL;
}

static void sx_worker_stop(void)
{
    pthread_mutex_lock(&g_sx_mx);
    g_sx_job.quit = 1;
    pthread_cond_broadcast(&g_sx_cv);
    pthread_mutex_unlock(&g_sx_mx);
    pthread_join(g_sx_thr, NULL);
}

/* ---- v2: the multi-holder candidate builder ------------------------------
 * spec 2026-08-22-hitme-remote-m-oracle sections 3.1 and 9.2.
 *
 * WHY NOT sx_cand_build(). Two reasons, and the second is the dangerous one.
 *
 * (1) v2's whole build is requester-side, so the two-core ticket would leave
 *     the HOME thread SPINNING on the ticket line for the entire build window
 *     -- cross-socket reads whose count scales with TIME, which the matched
 *     idle window (matched on HANDOFFS) does not cancel. Here the home thread
 *     blocks on a condvar instead and contributes nothing to the window.
 *
 * (2) Every candidate shares PA[16:6], so on any ONE holder core they all
 *     land in the same L2 set -- 16 ways. Past that the overflow is evicted,
 *     and a v2 candidate is DIRTY: the eviction is a writeback, the writeback
 *     reaches the home CHA, and HITME_HIT's umask list says a remote
 *     writeback HITS the entry (WBMTOE / WBMTOI_OR_S). So beyond ~16 每 built
 *     candidate could destroy one already built, the pressure would stop
 *     rising, and the K ladder would go FLAT -- a broken construction wearing
 *     the costume of a clean negative result. Spreading the candidates over n
 *     holders buys n x 16 ways, and P1's alloc_rate is what proves n was
 *     enough.
 *
 * The victim gets its OWN holder (group 1, g_req_cpu), excluded from the
 * candidate pool. Same trap, other end: if the victim shared a holder with
 * the candidates, their L2-set pressure would evict the victim's M copy, the
 * probe would find no remote holder, and the row would read as an eviction
 * BY THE STRUCTURE UNDER TEST. That is a false positive, so the separation is
 * not an optimisation. (The far socket's own local SF is still shared by
 * every holder -- see the blind spot in the spec's section 10.) */
enum { RM_G_CAND = 0, RM_G_VICT = 1 };

typedef struct {
    pthread_t th;
    int       cpu, group, idx, started;
} rm_w_t;

static struct {
    int    ncand;                       /* holders in the candidate group   */
    rm_w_t w[RM_MAX_HOLDERS + 1];       /* [0,ncand) candidates, [ncand] victim */
    int    nw;
    pthread_mutex_t mx;
    pthread_cond_t  cv;
    /* the job, published under mx */
    char         *base;
    const size_t *ids;
    size_t        n_ids;
    step_t        step;
    unsigned      rd;
    int           dry, group;
    int           gen, ndone, nexp, nready, quit;
} g_rmp = { .mx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void *rm_worker(void *p)
{
    rm_w_t *W = (rm_w_t *)p;
    plat_cpu_pin(W->cpu);
    (void)plat_cpu_ramp();
    int seen = 0;
    pthread_mutex_lock(&g_rmp.mx);
    g_rmp.nready++;
    pthread_cond_broadcast(&g_rmp.cv);
    for (;;) {
        while (g_rmp.gen == seen && !g_rmp.quit)
            pthread_cond_wait(&g_rmp.cv, &g_rmp.mx);
        if (g_rmp.quit) break;
        seen = g_rmp.gen;
        if (g_rmp.group != W->group) continue;   /* not this group's job */
        char        *base  = g_rmp.base;
        const size_t *ids  = g_rmp.ids;
        size_t        n    = g_rmp.n_ids;
        step_t        st   = g_rmp.step;
        unsigned      rd   = g_rmp.rd;
        int           dry  = g_rmp.dry;
        int           strd = (W->group == RM_G_CAND) ? g_rmp.ncand : 1;
        int           off  = W->idx;
        pthread_mutex_unlock(&g_rmp.mx);
        if (!dry) {
            host_op_result_t r;
            /* Enumerate the steps. This used to read `if STORE else LOAD`,
             * which silently turned every OTHER requester-side step into a
             * load -- and ST_EVICT_REQ is a requester-side step, so an arm
             * asking the holder to drop the line got a second load of it
             * instead and the holder kept its copy. That is the same silent
             * "built but not built" failure hb_step_twocore() exists to stop
             * on the two-core builder; this path had no such guard. Found
             * 2026-08-23 by the SNOOP_RESP split (--rm-probe-snoop): the
             * evict arms came back FORWARD-class, i.e. the far socket still
             * had the line. No arm shipped before that date reaches this
             * branch -- every RM_ARMS entry and both v2 candidate builds use
             * only ST_STORE_REQ / ST_LOAD_REQ. */
            switch (st) {
            case ST_STORE_REQ:
                for (size_t i = (size_t)off; i < n; i += (size_t)strd)
                    host_store_cacheable(
                        (volatile uint64_t *)(base + ids[i] * LINE_SIZE),
                        (uint64_t)rd << 32 | (i + 1), &r);
                break;
            case ST_LOAD_REQ:
                for (size_t i = (size_t)off; i < n; i += (size_t)strd)
                    host_load_cacheable(
                        (volatile uint64_t *)(base + ids[i] * LINE_SIZE), &r);
                break;
            case ST_EVICT_REQ:
                /* a buffer thrash, not a per-line op: it runs once per worker
                 * and ignores ids. The worker is parked on a far-package cpu,
                 * so this is that package's own evict buffer. */
                evict_hard(g_evict_buf[plat_cpu_pkg(g_req_cpu)], g_evict_bytes);
                break;
            default:
                fprintf(stderr, "rm_pool worker: step %s (%d) has no "
                        "implementation here -- a silently dropped build step "
                        "produces a plausible-looking result no gate catches\n",
                        hb_step_name(st), (int)st);
                abort();
            }
        }
        _mm_mfence();
        pthread_mutex_lock(&g_rmp.mx);
        g_rmp.ndone++;
        pthread_cond_broadcast(&g_rmp.cv);
    }
    pthread_mutex_unlock(&g_rmp.mx);
    return NULL;
}

/* Start ncand candidate holders on @cpus plus the dedicated victim holder on
 * g_req_cpu. Returns 0 on success. */
static int rm_pool_start(const int *cpus, int ncand)
{
    if (ncand < 1 || ncand > RM_MAX_HOLDERS) return 1;
    g_rmp.ncand = ncand;
    g_rmp.nw    = ncand + 1;
    for (int i = 0; i < ncand; i++) {
        g_rmp.w[i].cpu = cpus[i]; g_rmp.w[i].group = RM_G_CAND; g_rmp.w[i].idx = i;
    }
    g_rmp.w[ncand].cpu = g_req_cpu;
    g_rmp.w[ncand].group = RM_G_VICT;
    g_rmp.w[ncand].idx = 0;
    for (int i = 0; i < g_rmp.nw; i++) {
        if (pthread_create(&g_rmp.w[i].th, NULL, rm_worker, &g_rmp.w[i]) != 0) {
            fprintf(stderr, "rm_pool_start: pthread_create(holder cpu%d) "
                    "failed\n", g_rmp.w[i].cpu);
            return 1;
        }
        g_rmp.w[i].started = 1;
    }
    pthread_mutex_lock(&g_rmp.mx);
    while (g_rmp.nready < g_rmp.nw) pthread_cond_wait(&g_rmp.cv, &g_rmp.mx);
    pthread_mutex_unlock(&g_rmp.mx);
    return 0;
}

static void rm_pool_stop(void)
{
    if (!g_rmp.nw) return;
    pthread_mutex_lock(&g_rmp.mx);
    g_rmp.quit = 1;
    pthread_cond_broadcast(&g_rmp.cv);
    pthread_mutex_unlock(&g_rmp.mx);
    for (int i = 0; i < g_rmp.nw; i++)
        if (g_rmp.w[i].started) pthread_join(g_rmp.w[i].th, NULL);
    g_rmp.nw = 0;
}

/* Dispatch one requester-side step to a group and BLOCK until it is done.
 * The calling thread never spins, so it puts nothing in the counted window. */
static void rm_pool_run(int group, step_t st, char *base, const size_t *ids,
                        size_t n, unsigned rd, int dry)
{
    /* Without this the wait below never completes: nexp counts workers that
     * no longer exist. A build that hangs forever is worse than one that
     * fails, and the P3/P4 hand-off is exactly where the pool used to be
     * stopped too early. */
    if (g_rmp.nw <= 0) {
        fprintf(stderr, "rm_pool_run: the holder pool is not running -- a "
                "v2 build was requested after rm_pool_stop()\n");
        abort();
    }
    pthread_mutex_lock(&g_rmp.mx);
    g_rmp.base = base; g_rmp.ids = ids; g_rmp.n_ids = n;
    g_rmp.step = st;   g_rmp.rd = rd;   g_rmp.dry = dry;
    g_rmp.group = group;
    g_rmp.nexp = (group == RM_G_CAND) ? g_rmp.ncand : 1;
    g_rmp.ndone = 0;
    g_rmp.gen++;
    pthread_cond_broadcast(&g_rmp.cv);
    while (g_rmp.ndone < g_rmp.nexp) pthread_cond_wait(&g_rmp.cv, &g_rmp.mx);
    pthread_mutex_unlock(&g_rmp.mx);
}

/* sx_cand_build()'s contract, on the holder pool. Chunk-major like the
 * original, so a future multi-step v2 arm keeps the same per-chunk ordering. */
static void rm_cand_build(const step_t *build, char *base, const size_t *ids,
                          size_t K, unsigned rd, int chunk, int dry)
{
    step_t steps[MAX_STEPS];
    int nsteps = 0;
    if (!K) return;
    for (int i = 0; i < MAX_STEPS && build[i] != ST_END; i++)
        steps[nsteps++] = build[i];
    if (!nsteps) return;
    size_t c = chunk > 0 ? (size_t)chunk : K;
    for (size_t off = 0; off < K; off += c) {
        size_t len = K - off < c ? K - off : c;
        for (int i = 0; i < nsteps; i++) {
            if (sx_step_is_req(steps[i]))
                rm_pool_run(RM_G_CAND, steps[i], base, ids + off, len, rd, dry);
            else if (!dry)
                sx_do_step(steps[i], base, ids + off, len, rd);
        }
    }
    _mm_mfence();
}

/* ---- the v2 victim constructions ----------------------------------------
 * warm_m_rem is the measurement (spec section 1.2 step 1): ONE store, from
 * the victim's dedicated holder, and NO evict -- the holder must KEEP its M
 * copy, because the probe's whole meaning is that the home CHA has to snoop
 * it back. The other two are its controls; see the spec's section 4 P0. */
typedef struct {
    const char *name, *expect;
    step_t build[MAX_STEPS];
    int    has_holder;      /* a remote socket still holds the line at probe
                             * time -> the row-level snoop gate applies      */
} rm_arm_t;

/* [0, RM_A_GATE_N) decide the go/no-go. The two arms above that bound are
 * DIAGNOSTICS: they do not move the verdict, they answer the question a
 * failing remote_alloc_gate immediately raises -- "is it this construction,
 * or is it this harness/window/oracle?" -- inside the same run, the same 1 GiB
 * window and the same target CHA, instead of by comparing against a different
 * run on a different day. */
enum { RM_A_WARM = 0, RM_A_LOCAL, RM_A_KILL, RM_A_GATE_N,
       RM_A_FWD_CTL = RM_A_GATE_N, RM_A_NOFWD, RM_A_RD_NOFWD,
       RM_A_U5_HOME_EVICT, RM_A_FWD_E_REVICT, RM_A_FWD_M_REVICT,
       RM_A_HR_RR_HEV, RM_A_HR_RW_HEV, RM_A_HW_RR_HEV, RM_A_HW_RW_HEV,
       RM_A_HR_RR, RM_A_HR_RW, RM_A_N };
static const rm_arm_t RM_ARMS[RM_A_N] = {
    /* v2.1 (spec section 1.2, revised after P0): home store first, so the
     * remote RFO is served by a FORWARD -- the only thing that allocates a
     * HitMe entry on this part -- and the RFO then invalidates the home
     * copy, leaving the remote socket alone in M. */
    { "warm_m_rem",
      "HITME_LOOKUP>=0.50, HITME_HIT>=0.85, DIR_LOOKUP<=0.20, SNOOPS_SENT~1/op",
      { ST_STORE_HOME, ST_STORE_REQ, ST_END }, 1 },
    /* NEGATIVE control: no remote socket ever holds the line, so the home
     * CHA has no remote-holder directory entry to cache and nothing to snoop.
     * HitMe traffic here would mean the counted window is not measuring the
     * line under test. */
    { "local_only", "HITME_LOOKUP<=0.20 and SNOOPS_SENT~0/op",
      { ST_STORE_HOME, ST_END }, 0 },
    /* POSITIVE control: build the entry, then destroy it from the home side.
     * The home LOAD receives a forward, which Table 2-86 says CONVERTS (kills)
     * the entry, and the CLFLUSH then removes the local sharer the load just
     * created -- so the probe must fall all the way back to the in-memory
     * directory. No holder survives, hence has_holder = 0. */
    { "kill", "HITME_HIT<=0.15 and DIR_LOOKUP>=0.80",
      { ST_STORE_HOME, ST_STORE_REQ, ST_LOAD_HOME, ST_FLUSH_HOME, ST_END }, 0 },
    /* DIAGNOSTIC, not a gate: v1's own construction (warm_l_fwd) read through
     * v2's probe path. It is the ALLOCATION-side positive control that the
     * spec's P0 does not have -- kill proves the oracle can see an entry DIE,
     * this proves it can see one LIVE. If warm_m_rem reads hit=0 while this
     * reads hit~1 in the same window, on the same CHA, with the same probe,
     * then remote_store_no_alloc is a fact about the CONSTRUCTION and not
     * about the instrument. */
    { "warm_l_fwd_ctl", "DIAGNOSTIC positive control: HITME_HIT~1 (v1 build, "
      "v2 probe). Not a gate.",
      { ST_STORE_HOME, ST_LOAD_REQ, ST_END }, 1 },
    /* DIAGNOSTIC, not a gate, and its EXPECTED reading is hit ~= 0: this is
     * v2.0's original construction, one remote store to a line nobody holds.
     * It measured hit = 0.0000/op over 31 reps on 2026-08-22, which is what
     * killed v2.0 and what identified the allocation rule -- HitMe allocates
     * on a forward serving a remote request (Table 2-86 RSPFWDI_REM), not on
     * a remote request served from memory. It is kept because that is a
     * RESULT of this experiment, and a result worth re-confirming in every
     * run: if it ever reads ~1, the whole v2.1 revision needs revisiting. */
    { "warm_m_rem_nofwd", "DIAGNOSTIC, EXPECTED hit~0: v2.0's construction. "
      "A remote store to an uncached line is served from memory and "
      "allocates nothing. Not a gate.",
      { ST_STORE_REQ, ST_END }, 1 },
    /* DIAGNOSTIC, added 2026-08-23 to answer the obvious objection to the two
     * arms above: is the allocation rule about the FORWARD, or about the
     * OPCODE? warm_m_rem_nofwd's remote request is an RdInvOwn, and Table
     * 2-86 has an RdInvOwn-specific update umask, so "a remote store does not
     * allocate" could equally be read as "RdInvOwn does not allocate". This
     * arm is the same one-step, no-home-touch shape with a remote READ:
     * RdData/RdCode class, still served from memory, the remote socket still
     * ends up holding the line. Forward-rule => hit ~ 0 here too.
     * has_holder = 0 deliberately: a memory-served remote read may leave the
     * directory in S rather than A, in which case the probe legitimately
     * sends no snoop, and the row-level snoop gate would void the arm instead
     * of reporting it. The snoop column is printed either way. */
    { "warm_e_rem_nofwd", "DIAGNOSTIC: remote LOAD served from memory, no "
      "home touch. hit ~ 0 iff the rule is 'a forward allocates' rather than "
      "'RdInvOwn does not'. Not a gate.",
      { ST_LOAD_REQ, ST_END }, 0 },
    /* DIAGNOSTICS, added 2026-08-23: does an EVICTION remove the entry, or is
     * the structure lazily updated and left holding a stale record?
     *
     * u5_home_evict is the literal five-step sequence asked for: home store,
     * remote store, home read, home evict, home read (= the probe). Step 2
     * allocates through a forward; step 3 is a LOCAL request served by a
     * forward, which Table 2-86 DEALLOC_RSPFWDI_LOC says CONVERTS (kills) the
     * entry; step 4 removes the home copy so the probe cannot be answered by
     * the local SF and must surface the entry's real state. It differs from
     * the `kill` arm only in HOW the home copy goes away -- a capacity evict
     * is silent where a CLFLUSH is not -- so a disagreement between the two
     * would say the flush, not the touch, was doing the killing.
     *
     * The other two isolate the question the sequence raises: they let the
     * HOLDER drop the line instead, clean (silent, no message to the home
     * CHA) and dirty (a WbMtoI that the home CHA definitely sees). Clean-evict
     * survival is what v1's whole ways ladder rests on -- its victim is built
     * exactly this way -- but it has never been read through a HOME probe.
     * has_holder = 0 on all three: after the evict nobody need hold the line,
     * so requiring a snoop would void the rows instead of reporting them. A
     * snoop that IS sent when no cache holds the line is the signature of a
     * stale entry, and the column shows it. */
    { "u5_home_evict", "DIAGNOSTIC: home store, remote store, home read, home "
      "EVICT, probe. hit ~ 0 if the home read already killed the entry.",
      { ST_STORE_HOME, ST_STORE_REQ, ST_LOAD_HOME, ST_EVICT_HOME, ST_END }, 0 },
    { "fwd_e_remevict", "DIAGNOSTIC: home store, remote LOAD (forward = the "
      "alloc), remote silent CLEAN evict, probe. hit ~ 1 => the entry outlives "
      "its holder's eviction (lazy) and the probe snoops a cache that is "
      "already empty.",
      { ST_STORE_HOME, ST_LOAD_REQ, ST_EVICT_REQ, ST_END }, 0 },
    { "fwd_m_remevict", "DIAGNOSTIC: home store, remote STORE (forward = the "
      "alloc), remote DIRTY evict (WbMtoI), probe. hit ~ 0 expected -- the "
      "writeback is a message the home CHA acts on.",
      { ST_STORE_HOME, ST_STORE_REQ, ST_EVICT_REQ, ST_END }, 0 },
    /* ---- the 2x2 forward matrix (2026-08-23) --------------------------
     * Does ANY cross-socket forward leave an entry, or only a forward out of
     * a DIRTY home copy? Step 1 puts the line in a home cache (read -> E/S,
     * write -> M); step 2 is the remote request that must therefore be served
     * by a forward rather than by memory; step 3 removes the home copy so the
     * probe cannot be answered by the local SF and has to surface what the
     * CHA actually knows; step 4 is the probe. Table 2-86's allocating umask
     * says "RspIFwd* / local HitM-E fwd", i.e. E as well as M, so the
     * hypothesis predicts all four allocate.
     *
     * The last two repeat the read-first row WITHOUT step 3, to show what the
     * probe reads when the home socket still holds a copy (the CHA answers
     * locally and never consults HitMe). Their write-first partners already
     * exist above as warm_l_fwd_ctl and warm_m_rem. */
    { "hr_rr_hevict", "MATRIX: home read (E) -> remote read -> home evict",
      { ST_LOAD_HOME,  ST_LOAD_REQ,  ST_EVICT_HOME, ST_END }, 0 },
    { "hr_rw_hevict", "MATRIX: home read (E) -> remote store -> home evict",
      { ST_LOAD_HOME,  ST_STORE_REQ, ST_EVICT_HOME, ST_END }, 0 },
    { "hw_rr_hevict", "MATRIX: home store (M) -> remote read -> home evict",
      { ST_STORE_HOME, ST_LOAD_REQ,  ST_EVICT_HOME, ST_END }, 0 },
    { "hw_rw_hevict", "MATRIX: home store (M) -> remote store -> home evict",
      { ST_STORE_HOME, ST_STORE_REQ, ST_EVICT_HOME, ST_END }, 0 },
    { "hr_rr", "MATRIX control, no home evict: home read -> remote read",
      { ST_LOAD_HOME,  ST_LOAD_REQ,  ST_END }, 0 },
    { "hr_rw", "MATRIX control, no home evict: home read -> remote store",
      { ST_LOAD_HOME,  ST_STORE_REQ, ST_END }, 0 },
};

/* Run the current arm's victim construction. Requester-side steps go to the
 * victim's dedicated holder; home-side steps run on this thread, which is
 * left parked on the prober's core when the function returns. */
static void rm_vict_run(char *base, char **vlist, unsigned V)
{
    static size_t ids[SX_MAX_VICT];
    const step_t *build = g_rm_ctx.vict_build;
    if (V > SX_MAX_VICT) V = SX_MAX_VICT;
    for (unsigned i = 0; i < V; i++)
        ids[i] = (size_t)((vlist[i] - base) / LINE_SIZE);
    for (int i = 0; i < MAX_STEPS && build[i] != ST_END; i++) {
        if (sx_step_is_req(build[i]))
            rm_pool_run(RM_G_VICT, build[i], base, ids, V, 0x5Au, 0);
        else {
            plat_cpu_pin(g_home_cpu);
            sx_do_step(build[i], base, ids, V, 0x5Au);
        }
    }
    plat_cpu_pin(g_rm_ctx.probe_cpu);
    _mm_mfence();
}

/* Run one build on the two pinned cores. The caller must already be parked on
 * g_home_cpu; this function never migrates it. */
static void sx_cand_build(const step_t *build, char *base, const size_t *ids,
                          size_t K, unsigned rd, int chunk, int dry)
{
    sx_job_t *J = &g_sx_job;
    if (!K) return;
    J->nsteps = 0;
    for (int i = 0; i < MAX_STEPS && build[i] != ST_END; i++)
        J->steps[J->nsteps++] = build[i];
    if (!J->nsteps) return;
    J->base = base; J->ids = ids; J->K = K; J->rd = rd; J->dry = dry;
    J->chunk = chunk > 0 ? chunk : (int)K;
    long nchunk = (long)((K + (size_t)J->chunk - 1) / (size_t)J->chunk);
    J->total = nchunk * J->nsteps;
    *J->tickp = 0;
    _mm_mfence();
    pthread_mutex_lock(&g_sx_mx);
    J->gen++;                       /* launch the worker                   */
    pthread_cond_broadcast(&g_sx_cv);
    pthread_mutex_unlock(&g_sx_mx);
    sx_run_side(J, 0);              /* the home side runs on this thread   */
    pthread_mutex_lock(&g_sx_mx);
    while (J->done != J->gen) pthread_cond_wait(&g_sx_cv, &g_sx_mx);
    pthread_mutex_unlock(&g_sx_mx);
}

/* Kill every HitMe entry these lines may still hold, from the HOME socket.
 * A home load of a remotely-held line receives a forward, which Table 2-86
 * says CONVERTS (kills) the entry; the CLFLUSH then removes the local sharer
 * the load just created so the next trial starts from nothing. This is the
 * leftover guard: without it a shrink step measures the previous, larger
 * group's entries. */
static void sx_reset_lines(char *base, const size_t *ids, size_t n)
{
    host_op_result_t r;
    plat_cpu_pin(g_home_cpu);
    for (size_t i = 0; i < n; i++) {
        volatile uint64_t *l = (volatile uint64_t *)(base + ids[i] * LINE_SIZE);
        host_load_cacheable(l, &r);
        _mm_clflush((void *)l);
    }
    _mm_mfence();
}

/* the build-window CHA witness (spec §4.3): bracket the candidate build
 * itself, never a post-build read of G -- probing a candidate deallocates the
 * entry it proves. */
static void sx_build_witnessed(char *base, const size_t *ids, size_t K,
                               const step_t *build, unsigned rd,
                               int gate_slot, double gate, int chunk,
                               sx_wit_t *W)
{
    memset(W, 0, sizeof *W);
    W->run_cha = -1;
    if (!K && !g_sc_ctx.pre_k) { W->pass = 1; W->share = 1.0; W->ran = 0; return; }
    W->ran = 1;
    long handoffs = 0;
    /* the victim warm ends on the requester; park the home side on its own
     * core OUTSIDE the shutter -- no migration inside a counted window */
    plat_cpu_pin(g_home_cpu);

    /* v2 swaps in the holder pool and (once P0.5 has calibrated it) its own
     * witness slot set. Both reduce to the v1 objects while the mode is off. */
    const slot_t *wslots = g_rm_ctx.wit_slots ? g_rm_ctx.wit_slots
                         : (g_sx_wit_dirupd ? SX_WIT_SLOTS_DU : SX_WIT_SLOTS);
    plat_cha_program(g_cha, wslots, NUM_SLOTS);
    plat_cha_snap_t sa, sb;
    plat_cha_delta_t d;

    /* WORK: the real build. */
    plat_cha_snap(g_cha, &sa);
    plat_cha_shutter(g_cha, 0);
    uint64_t w0 = __rdtsc();
    if (g_sc_ctx.pre_k) {
        /* same builder split as the main build below: with the v2.1
         * construction the requester side must run on the HOLDER POOL, or
         * the own-set pre-build's K lines all land on one core's L2 set,
         * overflow it dirty, and the writeback kills the very entries it
         * just made (2026-08-23: a dirty eviction removes an entry, a clean
         * one does not -- hitme_remote_m_oracle README section 3d) */
        char *pb = g_sc_ctx.pre_base ? g_sc_ctx.pre_base : base;
        if (g_rm_ctx.on) rm_cand_build(build, pb, g_sc_ctx.pre_ids,
                                       g_sc_ctx.pre_k, rd,
                                       g_sc_ctx.pre_chunk, 0);
        else             sx_cand_build(build, pb, g_sc_ctx.pre_ids,
                                       g_sc_ctx.pre_k, rd,
                                       g_sc_ctx.pre_chunk, 0);
        handoffs += g_sx_job.total;
    }
    if (g_rm_ctx.on) rm_cand_build(build, base, ids, K, rd, chunk, 0);
    else             sx_cand_build(build, base, ids, K, rd, chunk, 0);
    handoffs += g_sx_job.total;
    uint64_t w_ticks = __rdtsc() - w0;
    plat_cha_shutter(g_cha, 1);
    plat_cha_snap(g_cha, &sb);
    plat_cha_delta(&sa, &sb, &d);
    for (int i = 0; i < PLAT_CHA_MAX; i++)
        for (int e = 0; e < NUM_SLOTS; e++)
            W->d[i][e] = plat_cha_at(&d, g_home_pkg, i, e);

    /* IDLE: the identical ticket sequence with the memory ops switched off,
     * so the two cores' handoff traffic is subtracted at matched COUNT. */
    plat_cha_snap(g_cha, &sa);
    plat_cha_shutter(g_cha, 0);
    uint64_t i0 = __rdtsc();
    if (g_sc_ctx.pre_k) {
        char *pb = g_sc_ctx.pre_base ? g_sc_ctx.pre_base : base;
        if (g_rm_ctx.on) rm_cand_build(build, pb, g_sc_ctx.pre_ids,
                                       g_sc_ctx.pre_k, rd,
                                       g_sc_ctx.pre_chunk, 1);
        else             sx_cand_build(build, pb, g_sc_ctx.pre_ids,
                                       g_sc_ctx.pre_k, rd,
                                       g_sc_ctx.pre_chunk, 1);
    }
    if (g_rm_ctx.on) rm_cand_build(build, base, ids, K, rd, chunk, 1);
    else             sx_cand_build(build, base, ids, K, rd, chunk, 1);
    /* Pad IDLE to WORK's WALL TIME. The ambient this window subtracts is
     * other-process traffic that arrives at a rate, not per handoff, so an
     * IDLE pass that finishes sooner than WORK under-subtracts it -- and the
     * residual lands on every slice at once, which is exactly what the
     * runner-up dominance term reads as "the build spread". The dry sequence
     * skips the memory ops, so under the v2.1 construction (one home store
     * plus one cross-socket RFO per line) it runs several times faster than
     * the real build; measured 2026-08-23, that alone dropped phase A's
     * per-rep witness pass rate to 39%. hm_vict_list_probe() has always
     * matched its two windows this way; this one now does too. */
    { uint64_t spent = __rdtsc() - i0;
      if (w_ticks > spent) spin_tsc(w_ticks - spent); }
    plat_cha_shutter(g_cha, 1);
    plat_cha_snap(g_cha, &sb);
    plat_cha_delta(&sa, &sb, &d);
    for (int i = 0; i < PLAT_CHA_MAX; i++)
        for (int e = 0; e < NUM_SLOTS; e++)
            W->d[i][e] -= plat_cha_at(&d, g_home_pkg, i, e);

    int tgt_cha = g_hm_target_cha;
    int64_t raw_sum = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        int64_t v = W->d[i][gate_slot];
        if (v < 0) v = 0;
        raw_sum += v;
        if (i == g_sx_sync_cha) { W->sync_delta = v; continue; }
        W->pkg_sum += v;
        if (i == tgt_cha) W->tgt = v;
        else if (v > W->run_delta) { W->run_delta = v; W->run_cha = i; }
    }
    W->handoffs  = g_rm_ctx.on ? 0 : handoffs;
    W->share_raw = raw_sum    > 0 ? (double)W->tgt / (double)raw_sum    : 0.0;
    W->share     = W->pkg_sum > 0 ? (double)W->tgt / (double)W->pkg_sum : 0.0;
    /* the denominator is every line the window built, both halves of a
     * phase-B pre+main pair -- one insert per line is the measured contract */
    { size_t kt = K + g_sc_ctx.pre_k;
      W->yield = kt ? (double)W->tgt / (double)kt : 0.0; }
    /* The carve-out is only legitimate while the sync slice carries the
     * handoff count and nothing else; if it carries more, the build really did
     * spread and the row is not a measurement.
     *
     * "AND NOTHING ELSE" HAS TO BE READ AGAINST THE WINDOW'S OWN AMBIENT
     * (2026-08-22). The handoff-only bound assumes a build of tens of lines,
     * which finishes in microseconds. --hitme-setcount's phase B builds tens
     * of THOUSANDS, and its window is ~25 ms wide; measured
     * log/hitme_setcount/smoke2, a 49128-line build put ~2000 TOR_INSERTS.IA
     * on EVERY slice of the home package -- including the sync one -- against
     * 51241 on the target. The build had plainly not spread (23:1), but the
     * bound 4 x 56 + 16 = 240 failed every row anyway. So the bound now also
     * admits what the run itself measured on the loudest OTHER non-target
     * slice: ambient the ticket did not cause. It still catches the thing it
     * was built for -- a build that really did spread onto the sync slice
     * would land there at TARGET scale, not at runner-up scale. Short builds
     * are unaffected (run_delta ~7 there moves the bound 208 -> 222). */
    int sync_ok = (W->sync_delta <= 4 * W->handoffs + 16 + 2 * W->run_delta);
    /* WHY NOT THE SPEC'S SHARE GATE (spec 4.3, share >= 0.85).
     * The build turns out to put EXACTLY one TOR_INSERTS.IA on target_cha per
     * candidate line -- measured 27-28 of 28, 64 of 64, 258 of 256. What the
     * share gate actually measures on this box is its DENOMINATOR: ~0.3
     * events/slice of other-process ambient that the matched idle window does
     * not cancel, i.e. ~10 counts spread over 30 slices however small K is.
     * At K=28 that caps share at ~0.74 for a build that landed 100% of its
     * lines on the target. So the share is REPORTED (both the spec formula and
     * the sync-carved one) but the GATE is the pair that actually separates
     * "went to target_cha" from "spread": the per-line yield, and dominance
     * over the loudest other slice at 4x -- twice the spec's 2x, because the
     * noise floor makes 2x cheap. Spec 4.3 updated to match. */
    W->pass = sync_ok
           && (W->yield >= 0.80)
           && ((double)W->run_delta <= 0.25 * (double)W->tgt + 3.0);
    (void)gate;
}

/* one formal trial: reset -> warm victim -> witnessed build -> probe once. */
static void sx_trial(char *base, const size_t *reset_ids, size_t n_reset,
                     const size_t *gids, size_t K,
                     char **vlist, unsigned V, const step_t *build,
                     unsigned rd, int gate_slot, double gate, int chunk,
                     uint64_t *ticks, sx_tr_t *T)
{
    memset(T, 0, sizeof *T);
    if (g_sc_ctx.nreset)
        for (int i = 0; i < g_sc_ctx.nreset; i++)
            sx_reset_lines(g_sc_ctx.reset[i].base, g_sc_ctx.reset[i].ids,
                           g_sc_ctx.reset[i].n);
    else
        sx_reset_lines(base, reset_ids, n_reset);
    /* v2: ONE store from the victim's dedicated holder, no silent evict --
     * the holder must KEEP M or the probe has nothing to snoop back. */
    if (g_rm_ctx.on) rm_vict_run(base, vlist, V);
    else             hm_vict_list_warm(vlist, V);
    sx_build_witnessed(g_sc_ctx.cand_base ? g_sc_ctx.cand_base : base,
                       gids, K, build, rd, gate_slot, gate, chunk, &T->w);

    smoke_pass_t P;
    static double pc[PLAT_CHA_MAX * NUM_SLOTS];
    memset(&P, 0, sizeof P);
    memset(pc, 0, sizeof pc);
    hm_vict_list_probe(vlist, V, ticks, &P, pc);
    /* Read the oracle at the victim's OWN home CHA, not as a home-package sum.
     * Every earlier HitMe mode had to sum 32 slices because it did not know
     * which one homed the victim; this one enumerated the victim BY its slice,
     * so summing would only fold in 31 slices' worth of other processes'
     * remote traffic. At V=1 the window is a single load and that ambient was
     * worth lookup 2-13/op of pure noise (smoke1..smoke4). The package sums
     * stay in P.cha_med[] as a diagnostic. */
    int tc = g_sx_probe_cha;
    double ops = V ? (double)V : 1.0;
    T->lookup = pc[tc * NUM_SLOTS + 0] / ops;
    T->hit    = pc[tc * NUM_SLOTS + 1] / ops;
    T->dir    = pc[tc * NUM_SLOTS + 2] / ops;
    T->lookup_pkg = P.cha_med[0]; T->hit_pkg = P.cha_med[1];
    T->dir_pkg = P.cha_med[2];
    T->lat_ns = (double)host_tsc_to_ns(P.q[1]);
    T->evicted = (T->hit <= 0.50 && T->dir >= 0.50);
    T->dead    = (T->hit <= 0.50 && T->lookup >= 0.50);
    if (g_rm_ctx.on) {
        /* Slot 3 is SNOOPS_SENT, not CLOCKTICKS (spec section 5.1). Only four
         * CHA counters exist, and at V=1 the clocktick sanity bound is nearly
         * vacuous (its own comment records legitimate |clktk/op| up to 34.5e3
         * against a limit of 320e3) while the snoop count is STRUCTURAL: a
         * probe of a line no remote socket still holds cannot send a snoop,
         * and that row is not a measurement whatever HITME_HIT reads. The
         * local_only control is exempt -- snp ~0/op there IS the expected
         * result, and its own gate is HITME_LOOKUP <= 0.20. */
        T->snp   = pc[tc * NUM_SLOTS + 3] / ops;
        T->clktk = 0.0;
        T->valid = g_rm_ctx.vict_has_holder ? (T->snp >= 0.50) : 1;
    } else {
        T->clktk  = P.cha_med[3];
        double ck = T->clktk < 0 ? -T->clktk : T->clktk;
        T->valid  = (T->lookup >= 0.50) && (ck <= HM_CLKTK_LIM_V(V));
    }
}

/* --- the aggregate over one (group, arm) cell ---------------------------- */
typedef struct {
    double evict_pct, dead_pct, valid_pct, build_pct;
    double lookup, hit, dir, miss, lat_ns, snp;
    double share, share_raw, yield;
    int64_t tgt, run_delta, sync_delta;
    int64_t tgt_med, run_med;   /* medians; the gate reads these (see above) */
    int     run_cha;
    int     reps;
} sx_cell_t;

/* The build-witness verdict for ONE cell (ds section 5.1, v4 amendment).
 * v1's per-rep rule (share >= gate, or yield + runner-up dominance per rep)
 * is defeated under the v2.1 construction by the holder pool's blocking
 * handoff: it puts a few IA inserts on every slice of the home package per
 * build, un-cancelled by the matched idle window, which at K=32 is the same
 * order as the build's own ~1-per-line signal. Taken on the cell's medians
 * the two terms separate cleanly again:
 *   yield  -- did each candidate line put its insert on the TARGET slice?
 *             A build that went somewhere else collapses this to ~0.
 *   2x     -- did the build SPRAY? A spray puts runner ~ target; the pool's
 *             floor sits at ~1/3 of target at K=32.
 * Kept out of sx_build_witnessed() so v1's per-rep numbers are untouched. */
static int sc_wit_cell_ok(double yield, int64_t tgt, int64_t runner)
{
    return yield >= 0.80 && yield <= 1.50
        && (double)tgt >= 2.0 * (double)runner;
}

static double sx_med(double *v, int n)
{
    if (n <= 0) return 0.0;
    plat_dist_t d;
    plat_dist_dbl(v, (unsigned)n, &d);
    return d.p50;
}

/* The ONE thing Stage E changes about this function. --hitme-maskscan sweeps
 * a mask over the set-index domain, so its two frozen CSV schemas carry a
 * (phase, mask) pair that setxways has no concept of. Rather than fork the
 * cell runner, the maskscan sets this context before each call and clears it
 * after; with .use = 0 -- setxways' state, and the initial one -- both writers
 * emit exactly the setxways rows, byte for byte. */
static struct {
    int         use;    /* 0 = setxways, 1 = maskscan, 2 = setcount        */
    int         phase;  /* maskscan                                        */
    uint32_t    mask;   /* maskscan                                        */
    const char *tag;    /* setcount: the phase letter                      */
    int         bit;    /* setcount: the hi bit under test, -1 when none   */
} g_sx_csv_ctx;

/* Run @reps trials of one group and summarise. Emits the per-rep per-CHA
 * witness rows so a failed gate can be read as spread / dead event / ambient
 * rather than only as a boolean. */
static void sx_run_cell(char *base, const size_t *reset_ids, size_t n_reset,
                        const size_t *gids, size_t K, char **vlist, unsigned V,
                        const step_t *build, int reps, int gate_slot,
                        double gate, int chunk, uint64_t *ticks,
                        FILE *csv_bcha, const char *arm, int target_id,
                        sx_cell_t *C)
{
    double lk[SX_MAX_REPS], hi[SX_MAX_REPS], di[SX_MAX_REPS];
    double la[SX_MAX_REPS], sh[SX_MAX_REPS], sr[SX_MAX_REPS], yl[SX_MAX_REPS];
    double sn[SX_MAX_REPS];
    /* per-rep target / runner deltas kept for the MEDIAN as well as the mean:
     * this box's witness window takes occasional bursts an order of magnitude
     * over the signal (measured 2026-08-23, anchor cell: mean target 125 vs
     * median 33), so the mean cannot carry a gate. The mean stays in the CSV
     * for continuity. */
    double tgv[SX_MAX_REPS], rnv[SX_MAX_REPS];
    int nev = 0, ndead = 0, nval = 0, nbld = 0;
    extern FILE *g_sx_csv_reps;
    int64_t tgt_sum = 0, run_sum = 0, sync_sum = 0;
    int run_cha = -1;

    memset(C, 0, sizeof *C);
    if (reps > SX_MAX_REPS) reps = SX_MAX_REPS;
    for (int r = 0; r < reps; r++) {
        sx_tr_t T;
        sx_trial(base, reset_ids, n_reset, gids, K, vlist, V, build,
                 (unsigned)r, gate_slot, gate, chunk, ticks, &T);
        lk[r] = T.lookup; hi[r] = T.hit; di[r] = T.dir;
        la[r] = T.lat_ns; sh[r] = T.w.share; sr[r] = T.w.share_raw;
        yl[r] = T.w.yield; sn[r] = T.snp;
        nev += T.evicted; ndead += T.dead; nval += T.valid; nbld += T.w.pass;
        tgt_sum += T.w.tgt; run_sum += T.w.run_delta;
        tgv[r] = (double)T.w.tgt; rnv[r] = (double)T.w.run_delta;
        sync_sum += T.w.sync_delta;
        if (T.w.run_cha >= 0) run_cha = T.w.run_cha;
        if (g_sx_csv_reps) {
            if (g_sx_csv_ctx.use == 1)
                fprintf(g_sx_csv_reps, "%d,0x%03x,", g_sx_csv_ctx.phase,
                        g_sx_csv_ctx.mask);
            else if (g_sx_csv_ctx.use == 2)
                fprintf(g_sx_csv_reps, "%s,%d,",
                        g_sx_csv_ctx.tag ? g_sx_csv_ctx.tag : "?",
                        g_sx_csv_ctx.bit);
            fprintf(g_sx_csv_reps,
                    "%d,%s,%zu,%d,%.4f,%.4f,%.4f,%.0f,%d,%d,%d,%lld,%lld,"
                    "%.4f,%.4f,%.4f,%.4f",
                    target_id, arm, K, r, T.lookup, T.hit, T.dir, T.lat_ns,
                    T.evicted, T.dead, T.w.pass, (long long)T.w.tgt,
                    (long long)T.w.run_delta, T.w.yield, T.w.share,
                    T.lookup_pkg, T.hit_pkg);
            /* v2 appends the snoop column; v1's schema is frozen, so the row
             * is byte-identical while the mode is off */
            if (g_rm_ctx.on) fprintf(g_sx_csv_reps, ",%.4f,%d", T.snp, T.valid);
            fputc('\n', g_sx_csv_reps);
        }
        /* v2's witness slot names are chosen at run time by P0.5, so the
         * per-CHA CSV must read them from the context, not from v1's table */
        const char *const *wname = g_rm_ctx.on && g_rm_ctx.wit_name[0]
                                 ? g_rm_ctx.wit_name
                                 : (g_sx_wit_dirupd ? SX_WIT_NAME_DU : SX_WIT_NAME);
        if (csv_bcha && T.w.ran)
            for (int i = 0; i < PLAT_CHA_MAX; i++) {
                int any = 0;
                for (int e = 0; e < NUM_SLOTS; e++) any |= (T.w.d[i][e] != 0);
                if (!any) continue;
                for (int e = 0; e < NUM_SLOTS; e++) {
                    if (g_sx_csv_ctx.use == 1)
                        fprintf(csv_bcha, "%d,%d,%s,0x%03x,%zu,%d,%d,%s,%lld\n",
                                target_id, g_sx_csv_ctx.phase, arm,
                                g_sx_csv_ctx.mask, K, r, i, wname[e],
                                (long long)T.w.d[i][e]);
                    else if (g_sx_csv_ctx.use == 2)
                        fprintf(csv_bcha, "%d,%s,%s,%d,%zu,%d,%d,%s,%lld\n",
                                target_id,
                                g_sx_csv_ctx.tag ? g_sx_csv_ctx.tag : "?", arm,
                                g_sx_csv_ctx.bit, K, r, i, wname[e],
                                (long long)T.w.d[i][e]);
                    else
                        fprintf(csv_bcha, "%d,%s,%zu,%d,%d,%s,%lld\n",
                                target_id, arm, K, r, i, wname[e],
                                (long long)T.w.d[i][e]);
                }
            }
    }
    C->reps      = reps;
    C->evict_pct = 100.0 * nev  / reps;
    C->dead_pct  = 100.0 * ndead / reps;
    C->valid_pct = 100.0 * nval / reps;
    C->build_pct = 100.0 * nbld / reps;
    C->lookup = sx_med(lk, reps); C->hit = sx_med(hi, reps);
    C->dir    = sx_med(di, reps); C->lat_ns = sx_med(la, reps);
    C->miss   = C->lookup - C->hit > 0 ? C->lookup - C->hit : 0.0;
    C->share  = sx_med(sh, reps); C->share_raw = sx_med(sr, reps);
    C->yield  = sx_med(yl, reps); C->snp = sx_med(sn, reps);
    C->tgt = tgt_sum / reps; C->run_delta = run_sum / reps;
    C->tgt_med = (int64_t)(sx_med(tgv, reps) + 0.5);
    C->run_med = (int64_t)(sx_med(rnv, reps) + 0.5);
    C->sync_delta = sync_sum / reps;
    C->run_cha = run_cha;
}

FILE *g_sx_csv_reps = NULL;

/* --- address-map measurement in OUR window ------------------------------- */

/* majority vote of @reps independent argmax probes, the re_addr_map_probe
 * idiom: 2 of 3 is a measurement, 1/1/1 is noise wearing a CHA id. */
static int sx_measure_cha(volatile uint64_t *va, int reps, int k)
{
    int vote[PLAT_CHA_MAX];
    memset(vote, 0, sizeof vote);
    int any = 0;
    for (int i = 0; i < reps; i++) {
        int c = plat_addr_cha_probe(g_cha, g_home_pkg, SX_W_REQ, va, k,
                                    NULL, NULL);
        if (c >= 0 && c < PLAT_CHA_MAX) { vote[c]++; any = 1; }
    }
    if (!any) return -1;
    int best = -1, bv = 0, tie = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        if (vote[i] > bv) { bv = vote[i]; best = i; tie = 0; }
        else if (vote[i] == bv && bv) tie = 1;
    }
    if (tie || bv * 2 <= reps) return -1;
    return best;
}

/* Measure base_cha + the 24 single-bit deltas inside THIS 1 GiB window, then
 * test that they compose by XOR. A saved map from another window contributes
 * the verified set-index range and a cross-check of the delta table -- never
 * base_cha, which is a property of PA[63:30]. */
static int sx_measure_map(plat_addr_map_t *M, char *base, uint64_t pa0,
                          int reps, int k, int nrand, int *rand_ok,
                          int *rand_tested)
{
    plat_addr_map_init(M);
    M->base_pa = pa0;
    M->sock    = g_home_pkg;
    M->node    = g_node;

    plat_cha_program(g_cha, SX_WIT_SLOTS, NUM_SLOTS);
    plat_cpu_pin(g_home_cpu);
    (void)plat_cpu_ramp();

    int bc = sx_measure_cha((volatile uint64_t *)base, reps, k);
    if (bc < 0) return -1;
    M->base_cha = bc;

    int seen[PLAT_CHA_MAX];
    memset(seen, 0, sizeof seen);
    seen[bc] = 1;
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++) {
        volatile uint64_t *va = (volatile uint64_t *)(base + (1ULL << b));
        int c = sx_measure_cha(va, reps, k);
        if (c < 0) continue;
        M->delta[b] = c ^ bc;
        seen[c] = 1;
    }
    uint64_t rs = 0x9E3779B97F4A7C15ULL;
    int ok = 0, tested = 0;
    for (int i = 0; i < nrand; i++) {
        rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
        uint64_t off = rs & PLAT_ADDR_WIN_MASK;
        int c = sx_measure_cha((volatile uint64_t *)(base + off), reps, k);
        if (c < 0) continue;
        int pred = plat_addr_cha_of(M, pa0 + off);
        if (pred < 0) continue;
        tested++; ok += (c == pred);
        seen[c] = 1;
    }
    M->lin_tested = tested; M->lin_ok = ok;
    M->linear = (tested > 0 && ok == tested);
    M->nslice = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) M->nslice += seen[i] != 0;
    if (rand_ok) *rand_ok = ok;
    if (rand_tested) *rand_tested = tested;
    return 0;
}

/* every line id in this window whose (slice,set) is the requested pair */
static size_t sx_enum(const plat_addr_map_t *M, uint64_t pa0, size_t nline,
                      int cha, uint32_t set, size_t *out, size_t max)
{
    size_t n = 0;
    for (size_t id = 0; id < nline && n < max; id++) {
        uint64_t pa = pa0 + id * LINE_SIZE;
        if (plat_addr_set_of(M, pa) != set) continue;
        if (plat_addr_cha_of(M, pa) != cha) continue;
        out[n++] = id;
    }
    return n;
}

static int sx_has(const char *list, const char *what)
{
    const char *p = list;
    size_t n = strlen(what);
    while ((p = strstr(p, what))) {
        char before = (p == list) ? ',' : p[-1];
        char after  = p[n];
        if ((before == ',' || before == ' ') && (after == ',' || after == 0))
            return 1;
        p += n;
    }
    return 0;
}


/* ---- the setup --hitme-setxways and --hitme-maskscan share ---------------
 * Both modes open the same 1 GiB window, measure the same address map inside
 * it, pick the same (target_cha, target_set), enumerate the same bucket and
 * run the same two entry gates. Only what they do with that bucket differs.
 * Keeping ONE copy is not tidiness: the addr_map gate, the sample gate and
 * the two-thread worker are the construction that makes either measurement
 * mean anything, and a second, drifting copy of them is how one mode ends up
 * silently weaker than the other.
 *
 * What is deliberately NOT here: the ticket line and the reset set. setxways
 * pins its ticket to a slice AND a set that no group uses, which the maskscan
 * cannot do (it sweeps the set index over the whole domain), and the two reset
 * sets are built from different bucket families. Those rules genuinely differ,
 * so they stay with their callers. */
typedef struct {
    plat_buf_t      buf;
    int             have_buf;
    int             worker;          /* the requester thread is running     */
    char           *base;
    uint64_t        pa0;
    size_t          nline;
    plat_addr_map_t M;
    int             rok, rtested;    /* random XOR-composition checks       */
    int             delta_match, delta_cmp;   /* vs the --map-in reference  */
    int             tcha;
    uint32_t        tset;
    size_t         *bucket;
    size_t          nb, n_form;      /* [0, n_form) formal, tail = samples  */
    int             nsamp;
    double          smatch_pct;
    int             dmesg0;
    long long       pf_h, pf_r;      /* MSR 0x1a4 as found on the two cores */
} sx_env_t;

static void sx_env_close(sx_env_t *E)
{
    if (E->worker) { sx_worker_stop(); E->worker = 0; }
    if (E->pf_h >= 0) plat_cpu_prefetch_restore(g_home_cpu, E->pf_h);
    if (E->pf_r >= 0) plat_cpu_prefetch_restore(g_req_cpu, E->pf_r);
    E->pf_h = E->pf_r = -1;
    if (E->have_buf) { plat_buf_free(&E->buf); E->have_buf = 0; }
}

static int sx_env_open(sx_env_t *E, const char *mode, unsigned V,
                       int set_lo, int set_hi, const char *set_src,
                       const plat_addr_map_t *ref, int have_ref,
                       size_t *bucket_store)
{
    memset(E, 0, sizeof *E);
    E->pf_h = E->pf_r = -1;
    /* ---- the 1 GiB window (spec §9.9: a 2 MiB fallback is a hard error) -- */
    plat_buf_t buf;
    if (plat_buf_alloc(&buf, SX_GIB, g_node, PLAT_PAGE_1G) != 0) {
        fprintf(stderr, "no 1 GiB hugepage on node %d -- this experiment needs "
                "one for dense same-set enumeration; a 2 MiB fallback would be "
                "a different mode, not the same measurement\n", g_node);
        return 1;
    }
    if (buf.nchunks != 1 || buf.chunks[0].bytes < SX_GIB) {
        fprintf(stderr, "1 GiB window is not one chunk (%zu chunks)\n",
                buf.nchunks);
        plat_buf_free(&buf); return 1;
    }
    E->buf = buf; E->have_buf = 1;
    char *base   = (char *)buf.chunks[0].virt;
    uint64_t pa0 = buf.chunks[0].phys;
    size_t nline = SX_GIB / LINE_SIZE;

    /* the window must be cold before anything is measured */
    plat_cpu_pin(g_home_cpu);
    for (size_t o = 0; o < SX_GIB; o += LINE_SIZE) _mm_clflush(base + o);
    _mm_mfence();

    plat_report_say(g_rep, "\n== %s: window pa=0x%012llx node=%d "
                    "home_cpu=%d req_cpu=%d ==\n", mode,
                    (unsigned long long)pa0, g_node, g_home_cpu, g_req_cpu);

    int dmesg0 = hm_dmesg_foreign();
    long long pf_h = plat_cpu_prefetch_disable(g_home_cpu);
    long long pf_r = plat_cpu_prefetch_disable(g_req_cpu);
    /* published IMMEDIATELY, not at the end: every failure path below exits
     * through sx_env_close(), and a run that returns with 0x1a4 = 0x2f left on
     * two cores poisons every later measurement on the box. */
    E->pf_h = pf_h; E->pf_r = pf_r;

    memset(&g_sx_job, 0, sizeof g_sx_job);
    static volatile long sx_tick_boot;  /* replaced once the window is mapped */
    g_sx_job.tickp = &sx_tick_boot;
    if (pthread_create(&g_sx_thr, NULL, sx_worker, &g_sx_job) != 0) {
        fprintf(stderr, "pthread_create(requester side) failed\n");
        sx_env_close(E);
        return 1;
    }
    E->worker = 1;
    pthread_mutex_lock(&g_sx_mx);
    while (!g_sx_job.ready) pthread_cond_wait(&g_sx_cv, &g_sx_mx);
    pthread_mutex_unlock(&g_sx_mx);

    /* ---- addr_map_gate: measure the map HERE, in this window ---------- */
    plat_addr_map_t M;
    int rok = 0, rtested = 0;
    int map_rc = sx_measure_map(&M, base, pa0, g_sx_scan_reps, g_sx_k,
                                g_sx_rand, &rok, &rtested);
    M.set_lo = set_lo; M.set_hi = set_hi;
    int delta_match = 0, delta_cmp = 0;
    if (have_ref)
        for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
            if (ref->delta[b] >= 0 && M.delta[b] >= 0) {
                delta_cmp++; delta_match += (ref->delta[b] == M.delta[b]);
            }
    int map_ok = (map_rc == 0 && M.base_cha >= 0 && M.linear);
    plat_report_say(g_rep, "   map: base_cha=%d nslice=%d linear=%d (%d/%d "
                    "random compositions) set=PA[%d:%d] (%s)%s\n",
                    M.base_cha, M.nslice, M.linear, rok, rtested,
                    set_hi, set_lo, set_src,
                    have_ref ? "" : "  [set range NOT re-verified here]");
    if (have_ref)
        plat_report_say(g_rep, "   map-in cross-check: %d/%d deltas identical "
                        "to %s\n", delta_match, delta_cmp, g_sx_map_in);
    if (!map_ok) {
        plat_report_say(g_rep, "   [FAIL] addr_map_gate\n");
        E->worker = 1; sx_env_close(E);
        return 1;
    }

    /* ---- the target (CHA,set) and its bucket -------------------------- */
    int tcha = g_hm_target_cha >= 0 ? g_hm_target_cha : M.base_cha;
    g_hm_target_cha = tcha;                    /* the witness gate reads it */
    uint32_t tset = g_sx_set >= 0 ? (uint32_t)g_sx_set
                                  : plat_addr_set_of(&M, pa0);
    g_sx_probe_cha = tcha;                     /* fixed for the whole run */

    size_t *bucket = bucket_store;
    size_t nb = sx_enum(&M, pa0, nline, tcha, tset, bucket, SX_MAX_BUCKET);
    plat_report_say(g_rep, "   target cha=%d set=%u -> %zu lines in this "
                    "window\n", tcha, tset, nb);
    if (nb < V + 8) {
        fprintf(stderr, "bucket too small (%zu)\n", nb);
        E->worker = 1; sx_env_close(E);
        return 1;
    }

    /* sample-gate lines come from the TAIL and are never used as formal
     * candidates or victims: a direct CHA probe is load+clflush, and the spec
     * keeps formal entries untouched until their own trial. */
    int nsamp = g_sx_nsample;
    if ((size_t)nsamp > nb / 4) nsamp = (int)(nb / 4);
    size_t n_form = nb - (size_t)nsamp;         /* [0, n_form) is formal    */

    int smatch = 0;
    for (int i = 0; i < nsamp; i++) {
        size_t id = bucket[n_form + (size_t)i];
        int c = sx_measure_cha((volatile uint64_t *)(base + id * LINE_SIZE),
                               g_sx_scan_reps, g_sx_k);
        smatch += (c == tcha);
    }
    double smatch_pct = nsamp ? (double)smatch / nsamp : 0.0;
    plat_report_say(g_rep, "   sample_cha_gate: %d/%d = %.2f (need >= 0.95)\n",
                    smatch, nsamp, smatch_pct);

    E->base = base; E->pa0 = pa0; E->nline = nline;
    E->M = M; E->rok = rok; E->rtested = rtested;
    E->delta_match = delta_match; E->delta_cmp = delta_cmp;
    E->tcha = tcha; E->tset = tset;
    E->bucket = bucket; E->nb = nb; E->n_form = n_form;
    E->nsamp = nsamp; E->smatch_pct = smatch_pct;
    E->dmesg0 = dmesg0; E->pf_h = pf_h; E->pf_r = pf_r;
    return 0;
}

static int run_hitme_setxways(void)
{
    /* ---- config ------------------------------------------------------- */
    int set_lo = 6, set_hi = 16;
    const char *set_src = "cli";
    plat_addr_map_t ref;
    int have_ref = 0;
    if (g_sx_map_in) {
        if (plat_addr_map_load(&ref, g_sx_map_in) != 0) {
            fprintf(stderr, "--map-in: cannot read %s\n", g_sx_map_in);
            return 1;
        }
        if (ref.set_lo <= 0 || ref.set_hi < ref.set_lo) {
            fprintf(stderr, "--map-in %s carries no VERIFIED set range "
                    "(set_lo=%d set_hi=%d); pass --set-bits explicitly\n",
                    g_sx_map_in, ref.set_lo, ref.set_hi);
            return 1;
        }
        set_lo = ref.set_lo; set_hi = ref.set_hi; set_src = "map_in";
        have_ref = 1;
    } else {
        if (sscanf(g_sx_setbits, "%d:%d", &set_lo, &set_hi) != 2
            || set_lo < 6 || set_hi < set_lo || set_hi > 29) {
            fprintf(stderr, "--set-bits wants lo:hi inside 6..29 (got %s)\n",
                    g_sx_setbits);
            return 1;
        }
    }
    uint64_t lad[SX_MAX_LADDER];
    int nlad = hm_parse_u64_list(g_sx_ladder, lad, SX_MAX_LADDER, "--k-ladder");
    if (nlad <= 0) return 1;
    /* v2 puts the event P0.5 calibrated in slot 0 of its own witness set
     * (spec section 4 P0.5); v1's two named choices are unchanged. */
    int gate_slot = g_rm_ctx.on ? 0
                  : (strcmp(g_sx_wit_evt, "requests_reads") == 0 ? SX_W_REQ
                                                                 : SX_W_TOR);
    if (!g_rm_ctx.on && strcmp(g_sx_wit_evt, "requests_reads")
        && strcmp(g_sx_wit_evt, "tor_ia")) {
        fprintf(stderr, "--build-cha-event must be tor_ia or requests_reads\n");
        return 1;
    }
    unsigned V = (unsigned)g_hm_victims;
    if (V < 1 || V > SX_MAX_VICT) {
        fprintf(stderr, "--victims must be 1..%d for --hitme-setxways "
                "(the spec's reduction arm wants 1)\n", SX_MAX_VICT);
        return 1;
    }
    int reps = g_hm_trials;
    if (reps < 1 || reps > SX_MAX_REPS) {
        fprintf(stderr, "--trials must be 1..%d\n", SX_MAX_REPS); return 1; }
    /* The shrink threshold is the whole reduction. At 60% of 5 reps a group
     * that evicts by luck is accepted, the shrink walks straight past the real
     * boundary, and the final re-test does not reproduce -- run1_20260822 shrank
     * 28 -> 24 on a single 3-of-5 row and the 15-rep re-test of that group read
     * 6.7%. The accept rule is therefore the SAME bar the ladder uses to call a
     * K evicting. */
    int sreps = g_sx_shrink_reps > 0 ? g_sx_shrink_reps
                                     : (reps / 2 > 9 ? reps / 2 : 9);
    const double SX_SHRINK_CUT = 85.0;

    /* the shared window / map / bucket / gate setup (sx_env_open) */
    static size_t bucket_store[SX_MAX_BUCKET];
    sx_env_t E;
    if (sx_env_open(&E, "setxways", V, set_lo, set_hi, set_src,
                    &ref, have_ref, bucket_store) != 0)
        return 1;
    /* aliases, so the rest of this function reads exactly as it did before
     * the setup was factored out */
    char           *base   = E.base;
    uint64_t        pa0    = E.pa0;
    size_t          nline  = E.nline;
    plat_addr_map_t M      = E.M;
    int             rok    = E.rok,    rtested = E.rtested;
    int             tcha   = E.tcha;
    uint32_t        tset   = E.tset;
    size_t         *bucket = E.bucket;
    size_t          nb     = E.nb,     n_form  = E.n_form;
    double          smatch_pct = E.smatch_pct;
    int             dmesg0 = E.dmesg0;
    long long       pf_h   = E.pf_h,   pf_r    = E.pf_r;
    plat_buf_t      buf    = E.buf;
    size_t         *vict_ids = bucket;          /* victims: the first V     */
    size_t         *cand_ids = bucket + V;      /* candidates: the rest     */
    size_t          n_cand   = n_form - V;
    (void)pf_h; (void)pf_r; (void)buf;

    /* ---- control buckets ---------------------------------------------- */
    static size_t b_oset[SX_MAX_BUCKET], b_ocha[SX_MAX_BUCKET];
    uint32_t nsets = plat_addr_nsets(&M);
    uint32_t oset  = (tset + nsets / 2) & (nsets - 1);
    int      ocha  = tcha ^ 1;                 /* delta[6]=1: the next line */
    size_t n_oset = sx_enum(&M, pa0, nline, tcha, oset, b_oset, SX_MAX_BUCKET);
    size_t n_ocha = sx_enum(&M, pa0, nline, ocha, tset, b_ocha, SX_MAX_BUCKET);
    plat_report_say(g_rep, "   controls: same_cha_other_set (cha=%d set=%u, "
                    "%zu lines), same_set_other_cha (cha=%d set=%u, %zu lines)\n",
                    tcha, oset, n_oset, ocha, tset, n_ocha);

    /* The two-core ticket line. Chosen, not inherited: a different slice AND a
     * different set from every group this run will build, so its unavoidable
     * cross-socket ping-pong is a NAMED instrument cost on a known slice
     * instead of an unattributed spread inside the witness. */
    size_t sync_id = 0;
    /* v2 builds on the holder pool, which synchronises on a condvar rather
     * than on a shared cache line. There is no ticket traffic to attribute,
     * so carving a slice out of the witness denominator would only subtract
     * that slice's REAL build traffic -- and the sync_ok check would then
     * gate on ambient the run does not own. */
    if (g_rm_ctx.on) {
        g_sx_sync_cha = -1;
        g_sx_job.tickp = &sx_tick_unused;
        plat_report_say(g_rep, "   two-core ticket line: not used (v2 "
                        "synchronises the holder pool on a condvar)\n");
        goto ticket_done;
    }
    for (size_t id = 1; id < nline; id++) {
        uint64_t pa = pa0 + id * LINE_SIZE;
        int c = plat_addr_cha_of(&M, pa);
        uint32_t st = plat_addr_set_of(&M, pa);
        if (c < 0 || c == tcha || c == ocha) continue;
        if (st == tset || st == oset) continue;
        sync_id = id; break;
    }
    if (!sync_id) {
        fprintf(stderr, "no line available for the sync ticket\n");
        sx_worker_stop(); plat_buf_free(&buf); return 1;
    }
    g_sx_sync_cha  = plat_addr_cha_of(&M, pa0 + sync_id * LINE_SIZE);
    g_sx_job.tickp = (volatile long *)(base + sync_id * LINE_SIZE);
    *g_sx_job.tickp = 0;
    plat_report_say(g_rep, "   two-core ticket line: id=%zu cha=%d set=%u "
                    "(carved out of the witness denominator, cross-checked "
                    "against the handoff count)\n", sync_id, g_sx_sync_cha,
                    plat_addr_set_of(&M, pa0 + sync_id * LINE_SIZE));
ticket_done:;

    /* the reset set: every line any arm of this run may have touched, so a
     * shrink step can never inherit the previous group's entries */
    static size_t reset_ids[3 * SX_MAX_BUCKET];
    size_t n_reset = 0;
    for (size_t i = 0; i < nb; i++)     reset_ids[n_reset++] = bucket[i];
    for (size_t i = 0; i < n_oset; i++) reset_ids[n_reset++] = b_oset[i];
    for (size_t i = 0; i < n_ocha; i++) reset_ids[n_reset++] = b_ocha[i];

    char    *vlist[SX_MAX_VICT];
    uint64_t ticks[SX_MAX_VICT];
    for (unsigned i = 0; i < V; i++)
        vlist[i] = base + vict_ids[i] * LINE_SIZE;

    /* ---- CSVs ---------------------------------------------------------- */
    FILE *c_tgt = smoke_csv_open(RM_CSV("hitme_setxways_targets.csv", "hm2_targets.csv"));
    FILE *c_lad = smoke_csv_open(RM_CSV("hitme_setxways_ladder.csv", "hm2_ladder.csv"));
    FILE *c_bch = smoke_csv_open(RM_CSV("hitme_setxways_build_cha.csv", "hm2_build_cha.csv"));
    FILE *c_att = smoke_csv_open(RM_CSV("hitme_setxways_attempts.csv", "hm2_attempts.csv"));
    FILE *c_fin = smoke_csv_open(RM_CSV("hitme_setxways_final.csv", "hm2_final.csv"));
    if (c_bch) fprintf(c_bch, "target_id,arm,K,rep,cha,event_name,delta\n");
    g_sx_csv_reps = smoke_csv_open(RM_CSV("hitme_setxways_reps.csv", "hm2_reps.csv"));
    if (g_sx_csv_reps)
        fprintf(g_sx_csv_reps, "target_id,arm,K,rep,lookup,hit,dir,lat_ns,"
                "evicted,entry_dead,build_pass,target_cha_delta,runner_delta,"
                "yield,share,lookup_pkg,hit_pkg%s\n",
                g_rm_ctx.on ? ",snoops_sent,row_valid" : "");
    if (c_lad) fprintf(c_lad,
        "target_id,arm,K,reps,evict_pct,empty_pct,build_cha_pass,"
        "target_cha_share,target_cha_share_raw,sync_cha,sync_cha_delta,"
        "target_cha_delta,runner_cha,runner_delta,"
        "victim_lookup_med_per_op,victim_hit_med_per_op,victim_dir_med_per_op,"
        "victim_miss_derived_med_per_op,victim_lat_med_ns,verdict\n");
    if (c_att) fprintf(c_att,
        "target_id,phase,group_size,reps,evict_pct,empty_pct,build_cha_pass,"
        "target_cha_share,decision,verdict\n");
    if (c_fin) fprintf(c_fin,
        "target_id,test,group_size,reps,evict_pct,build_cha_pass,"
        "target_cha_share,victim_lookup_med_per_op,victim_hit_med_per_op,"
        "victim_dir_med_per_op,verdict\n");
    plat_report_csv_header(g_rep,
        "arm,K,reps,evict_pct,build_cha_pass,target_cha_share,"
        "hit_med,dir_med,lookup_med,lat_med_ns");

    /* ---- victim_n0_gate + the K ladder ---------------------------------
     * v2 (spec 2026-08-22-hitme-remote-m-oracle section 4 P3) keeps this
     * function's SHAPE verbatim -- the K ladder, the eviction rule, the
     * shrink, the three controls -- and swaps only the construction: the
     * candidate becomes one remote store, and the generic-pressure control
     * becomes "K lines with no remote holder" instead of "K lines read from
     * DRAM", because in v2 that is what "allocates no HitMe entry" means. */
    const step_t *ALLOC   = HM_ARMS[g_rm_ctx.on ? HM_A_ALLOC_M_REM
                                                : HM_A_ALLOC].build;
    const step_t *NOALLOC = HM_ARMS[g_rm_ctx.on ? HM_A_LOCAL_ONLY
                                                : HM_A_NOALLOC].build;
    const char *A_NAME  = HM_ARMS[g_rm_ctx.on ? HM_A_ALLOC_M_REM
                                              : HM_A_ALLOC].name;
    const char *NA_NAME = HM_ARMS[g_rm_ctx.on ? HM_A_LOCAL_ONLY
                                              : HM_A_NOALLOC].name;
    sx_cell_t n0; memset(&n0, 0, sizeof n0);
    double empty_pct = 0.0;
    int n0_gate = -1;

    plat_report_say(g_rep, "\n   %-6s %8s %8s %8s %8s %8s %9s %8s %8s %8s\n",
                    "K", "evict%", "hit", "dir", "lookup", "lat_ns",
                    "cha_share", "yield", "tgt_dlt", "bld_ok%");
    uint64_t K_ev = 0;
    sx_cell_t cells[SX_MAX_LADDER];
    for (int i = 0; i < nlad; i++) {
        size_t K = (size_t)lad[i];
        if (K > n_cand) {
            plat_report_say(g_rep, "   K=%zu exceeds the bucket (%zu) -- "
                            "stopping the ladder here\n", K, n_cand);
            nlad = i;
            break;
        }
        sx_run_cell(base, reset_ids, n_reset, cand_ids, K, vlist, V,
                    ALLOC, reps, gate_slot, g_sx_gate, g_sx_chunk, ticks,
                    c_bch, A_NAME, 0, &cells[i]);
        sx_cell_t *C = &cells[i];
        if (K == 0) {
            n0 = *C; empty_pct = C->evict_pct;
            n0_gate = (C->hit >= 0.85 && C->dir <= 0.20);
        }
        const char *v = C->build_pct < 50.0 ? "bad_cha_witness"
                      : C->valid_pct < 50.0 ? "invalid_probe"
                      : C->evict_pct >= 90.0 ? "evicting" : "keep";
        plat_report_say(g_rep, "   %-6zu %8.1f %8.4f %8.4f %8.4f %8.0f "
                        "%9.3f %8.3f %8lld %8.1f  %s\n", K, C->evict_pct,
                        C->hit, C->dir, C->lookup, C->lat_ns, C->share,
                        C->yield, (long long)C->tgt, C->build_pct, v);
        if (c_lad)
            fprintf(c_lad, "0,%s,%zu,%d,%.1f,%.1f,%d,%.4f,%.4f,%d,"
                    "%lld,%lld,%d,%lld,%.4f,%.4f,%.4f,%.4f,%.0f,%s\n",
                    A_NAME, K, C->reps, C->evict_pct, empty_pct,
                    C->build_pct >= 50.0, C->share, C->share_raw,
                    g_sx_sync_cha, (long long)C->sync_delta,
                    (long long)C->tgt, C->run_cha, (long long)C->run_delta,
                    C->lookup, C->hit, C->dir, C->miss, C->lat_ns, v);
        plat_report_csv_row(g_rep, "%s,%zu,%d,%.1f,%d,%.4f,%.4f,%.4f,"
                            "%.4f,%.0f", A_NAME, K, C->reps, C->evict_pct,
                            C->build_pct >= 50.0, C->share, C->hit, C->dir,
                            C->lookup, C->lat_ns);
        if (!K_ev && K > 0 && C->evict_pct >= 90.0 && C->build_pct >= 50.0
            && empty_pct <= 5.0)
            K_ev = (uint64_t)K;
    }

    /* ---- the ladder's crossing points ----------------------------------
     * Local-SF-class replacement is not known to be LRU on this rig, so the
     * transition is a RAMP, not a threshold: report where it crosses 50% and
     * where it becomes reliable, and let the shrink try (and be allowed to
     * fail) to find a 1-minimal group underneath it. */
    double k50 = 0.0;
    uint64_t k90 = 0;
    for (int i = 1; i < nlad; i++) {
        if (cells[i].evict_pct >= 50.0 && cells[i - 1].evict_pct < 50.0
            && k50 == 0.0) {
            double lo = (double)lad[i - 1], hi = (double)lad[i];
            double el = cells[i - 1].evict_pct, eh = cells[i].evict_pct;
            k50 = (eh > el) ? lo + (hi - lo) * (50.0 - el) / (eh - el) : hi;
        }
        if (!k90 && cells[i].evict_pct >= 90.0) {
            int holds = 1;
            for (int j = i + 1; j < nlad; j++)
                if (cells[j].evict_pct < 80.0) holds = 0;
            if (holds) k90 = lad[i];
        }
    }
    plat_report_say(g_rep, "\n   ladder crossing: 50%% at K~%.1f, "
                    ">=90%% from K=%llu\n", k50, (unsigned long long)k90);

    /* ---- §4.4 reduction ------------------------------------------------ */
    static size_t G[SX_MAX_BUCKET];
    int ng = 0, reduced = 0;
    if (K_ev && !g_sx_noreduce) {
        ng = (int)K_ev;
        for (int i = 0; i < ng; i++) G[i] = cand_ids[i];
        hm_shuffle(G, (size_t)ng);
        plat_report_say(g_rep, "\n   reduction from |G|=%d (%d reps/test)\n",
                        ng, sreps);
        int guard = 0;
        while (ng > 1 && guard++ < 4096) {
            int progress = 0;
            for (int frac = 2; frac <= 4 && !progress; frac *= 2) {
                int part = ng / frac;
                if (part < 1) break;
                for (int p = 0; p < frac && !progress; p++) {
                    sx_cell_t C;
                    int off = p * part;
                    int len = (p == frac - 1) ? ng - off : part;
                    sx_run_cell(base, reset_ids, n_reset, G + off, (size_t)len,
                                vlist, V, ALLOC, sreps, gate_slot, g_sx_gate,
                                g_sx_chunk, ticks, c_bch, A_NAME, 0, &C);
                    int keep = (C.evict_pct >= SX_SHRINK_CUT && C.build_pct >= 50.0);
                    if (c_att)
                        fprintf(c_att, "0,split%d,%d,%d,%.1f,%.1f,%d,%.4f,"
                                "%s,%s\n", frac, len, sreps, C.evict_pct,
                                empty_pct, C.build_pct >= 50.0, C.share,
                                keep ? "keep" : "drop",
                                C.build_pct >= 50.0 ? "ok" : "bad_cha_witness");
                    if (keep) {
                        memmove(G, G + off, (size_t)len * sizeof(size_t));
                        ng = len; progress = 1;
                        plat_report_say(g_rep, "     1/%d part %d evicts "
                                        "-> |G|=%d\n", frac, p, ng);
                    }
                }
            }
            if (progress) continue;
            int removed = 0;
            for (int i = 0; i < ng && guard++ < 4096; i++) {
                size_t x = G[i];
                G[i] = G[ng - 1];
                sx_cell_t C;
                sx_run_cell(base, reset_ids, n_reset, G, (size_t)(ng - 1),
                            vlist, V, ALLOC, sreps, gate_slot, g_sx_gate,
                            g_sx_chunk, ticks, c_bch, A_NAME, 0, &C);
                int keep = (C.evict_pct >= SX_SHRINK_CUT && C.build_pct >= 50.0);
                if (c_att)
                    fprintf(c_att, "0,single-remove,%d,%d,%.1f,%.1f,%d,%.4f,"
                            "%s,%s\n", ng - 1, sreps, C.evict_pct, empty_pct,
                            C.build_pct >= 50.0, C.share,
                            keep ? "removed" : "kept",
                            C.build_pct >= 50.0 ? "ok" : "bad_cha_witness");
                if (keep) { ng--; removed = 1; i--; }
                else      { G[i] = x; }
            }
            if (!removed) break;
        }
        reduced = 1;
        plat_report_say(g_rep, "   reduction settled at |G|=%d\n", ng);
    }

    /* ---- §5 controls ---------------------------------------------------- */
    size_t Kc = K_ev ? (size_t)K_ev : (size_t)lad[nlad - 1];
    if (Kc > n_cand) Kc = n_cand;
    sx_cell_t c_noal, c_os, c_oc, c_G;
    int have_noal = 0, have_os = 0, have_oc = 0, have_G = 0;
    memset(&c_noal, 0, sizeof c_noal); memset(&c_os, 0, sizeof c_os);
    memset(&c_oc, 0, sizeof c_oc);     memset(&c_G, 0, sizeof c_G);

    plat_report_say(g_rep, "\n   controls at K=%zu (%d reps)\n", Kc, reps);
    if (sx_has(g_sx_ctrls, "noalloc")) {
        sx_run_cell(base, reset_ids, n_reset, cand_ids, Kc, vlist, V,
                    NOALLOC, reps, gate_slot, g_sx_gate, g_sx_chunk, ticks,
                    c_bch, NA_NAME, 0, &c_noal);
        have_noal = 1;
        plat_report_say(g_rep, "     noalloc_dram         evict%%=%.1f "
                        "hit=%.4f dir=%.4f share=%.3f\n", c_noal.evict_pct,
                        c_noal.hit, c_noal.dir, c_noal.share);
    }
    if (sx_has(g_sx_ctrls, "same_cha_other_set") && n_oset >= Kc) {
        sx_run_cell(base, reset_ids, n_reset, b_oset, Kc, vlist, V,
                    ALLOC, reps, gate_slot, g_sx_gate, g_sx_chunk, ticks,
                    c_bch, "same_cha_other_set", 0, &c_os);
        have_os = 1;
        plat_report_say(g_rep, "     same_cha_other_set   evict%%=%.1f "
                        "hit=%.4f dir=%.4f share=%.3f\n", c_os.evict_pct,
                        c_os.hit, c_os.dir, c_os.share);
    }
    if (sx_has(g_sx_ctrls, "same_set_other_cha") && n_ocha >= Kc) {
        /* the witness gate is about target_cha; this arm deliberately drives
         * another slice, so read its share as "did it go where we aimed",
         * not as a gate. */
        int save = g_hm_target_cha;
        g_hm_target_cha = ocha;
        sx_run_cell(base, reset_ids, n_reset, b_ocha, Kc, vlist, V,
                    ALLOC, reps, gate_slot, g_sx_gate, g_sx_chunk, ticks,
                    c_bch, "same_set_other_cha", 0, &c_oc);
        g_hm_target_cha = save;
        have_oc = 1;
        plat_report_say(g_rep, "     same_set_other_cha   evict%%=%.1f "
                        "hit=%.4f dir=%.4f share(on cha%d)=%.3f\n",
                        c_oc.evict_pct, c_oc.hit, c_oc.dir, ocha, c_oc.share);
    }
    if (reduced && ng > 0) {
        sx_run_cell(base, reset_ids, n_reset, G, (size_t)ng, vlist, V,
                    ALLOC, reps, gate_slot, g_sx_gate, g_sx_chunk, ticks,
                    c_bch, "final_G", 0, &c_G);
        have_G = 1;
        plat_report_say(g_rep, "     final G (|G|=%d)      evict%%=%.1f "
                        "hit=%.4f dir=%.4f share=%.3f\n", ng, c_G.evict_pct,
                        c_G.hit, c_G.dir, c_G.share);
    }

    sx_worker_stop();
    plat_cpu_prefetch_restore(g_home_cpu, pf_h);
    plat_cpu_prefetch_restore(g_req_cpu, pf_r);
    int dmesg1 = hm_dmesg_foreign();

    /* ---- verdict -------------------------------------------------------- */
    const char *ver;
    int final_n = reduced ? ng : (K_ev ? (int)K_ev : 0);
    int build_ok_at_top = 1;
    for (int i = 0; i < nlad; i++)
        if (lad[i] > 0 && cells[i].build_pct < 50.0) build_ok_at_top = 0;

    if (dmesg0 >= 0 && dmesg1 >= 0 && dmesg1 > dmesg0)      ver = "contaminated";
    else if (smatch_pct < 0.95)                             ver = "bad_addr_map";
    else if (n0_gate == 0)                                  ver = "victim_gate_failed";
    else if (empty_pct > 5.0)                               ver = "empty_noisy";
    else if (K_ev && (have_noal && c_noal.evict_pct >= 50.0))  ver = "generic_pressure";
    else if (K_ev && (have_os && c_os.evict_pct >= 50.0))      ver = "generic_pressure";
    else if (K_ev && (have_oc && c_oc.evict_pct >= 50.0))      ver = "generic_pressure";
    else if (K_ev && reduced && have_G && c_G.evict_pct < 85.0)
                                                            ver = "apparent_ways_ramp";
    else if (K_ev)                                          ver = "apparent_ways_ok";
    else if (build_ok_at_top)                               ver = "flat_same_set";
    else                                                    ver = "bad_cha_witness";

    if (c_tgt) {
        fprintf(c_tgt, "target_id,target_cha,target_set,victim_id,victim_pa,"
                "n_candidates,addr_map_path,window_base_pa,sample_cha_match,"
                "verdict\n");
        fprintf(c_tgt, "0,%d,%u,%zu,0x%llx,%zu,%s,0x%llx,%.4f,%s\n",
                tcha, tset, vict_ids[0],
                (unsigned long long)(pa0 + vict_ids[0] * LINE_SIZE), n_cand,
                g_sx_map_in ? g_sx_map_in : "(measured in-window)",
                (unsigned long long)pa0, smatch_pct, ver);
    }
    if (c_fin) {
        fprintf(c_fin, "0,empty,0,%d,%.1f,1,%.4f,%.4f,%.4f,%.4f,%s\n",
                n0.reps, n0.evict_pct, n0.share, n0.lookup, n0.hit, n0.dir,
                n0_gate ? "n0_ok" : "victim_gate_failed");
        if (have_G)
            fprintf(c_fin, "0,G,%d,%d,%.1f,%d,%.4f,%.4f,%.4f,%.4f,%s\n",
                    ng, c_G.reps, c_G.evict_pct, c_G.build_pct >= 50.0,
                    c_G.share, c_G.lookup, c_G.hit, c_G.dir, ver);
        if (have_noal)
            fprintf(c_fin, "0,%s,%zu,%d,%.1f,%d,%.4f,%.4f,%.4f,"
                    "%.4f,%s\n", NA_NAME, Kc, c_noal.reps, c_noal.evict_pct,
                    c_noal.build_pct >= 50.0, c_noal.share, c_noal.lookup,
                    c_noal.hit, c_noal.dir,
                    c_noal.evict_pct >= 50.0 ? "generic_pressure" : "control_ok");
        if (have_os)
            fprintf(c_fin, "0,same_cha_other_set,%zu,%d,%.1f,%d,%.4f,%.4f,"
                    "%.4f,%.4f,%s\n", Kc, c_os.reps, c_os.evict_pct,
                    c_os.build_pct >= 50.0, c_os.share, c_os.lookup, c_os.hit,
                    c_os.dir,
                    c_os.evict_pct >= 50.0 ? "generic_pressure" : "control_ok");
        if (have_oc)
            fprintf(c_fin, "0,same_set_other_cha,%zu,%d,%.1f,%d,%.4f,%.4f,"
                    "%.4f,%.4f,%s\n", Kc, c_oc.reps, c_oc.evict_pct,
                    c_oc.build_pct >= 50.0, c_oc.share, c_oc.lookup, c_oc.hit,
                    c_oc.dir,
                    c_oc.evict_pct >= 50.0 ? "generic_pressure" : "control_ok");
    }

    plat_report_kv(g_rep, "design_spec",
                   "doc/specs/done/2026-08-22-hitme-setxways-reduction-ds.zh.md");
    plat_report_kv_int(g_rep, "target_cha", tcha);
    plat_report_kv_int(g_rep, "target_set", (long long)tset);
    plat_report_kv(g_rep, "addr_map_path", "%s",
                   g_sx_map_in ? g_sx_map_in : "(measured in-window)");
    plat_report_kv(g_rep, "set_bits_source", "%s", set_src);
    plat_report_kv_int(g_rep, "set_lo", set_lo);
    plat_report_kv_int(g_rep, "set_hi", set_hi);
    plat_report_kv(g_rep, "candidate_page", "1G");
    plat_report_kv(g_rep, "build_cha_event", "%s",
                   gate_slot == SX_W_REQ ? "REQUESTS.READS" : "TOR_INSERTS.IA");
    plat_report_kv_dbl(g_rep, "build_cha_share_gate", g_sx_gate);
    plat_report_kv_int(g_rep, "sync_ticket_cha", g_sx_sync_cha);
    plat_report_kv_dbl(g_rep, "victim_hit_hi", 0.85);
    plat_report_kv_dbl(g_rep, "victim_dir_lo", 0.20);
    plat_report_kv_dbl(g_rep, "evict_hit_cut", 0.50);
    plat_report_kv_dbl(g_rep, "evict_dir_cut", 0.50);
    plat_report_kv_bool(g_rep, "prefetch_disabled", 1);
    plat_report_kv_int(g_rep, "window_base_pa", (long long)pa0);
    plat_report_kv_int(g_rep, "bucket_lines", (long long)nb);
    plat_report_kv_dbl(g_rep, "sample_cha_match", smatch_pct);
    plat_report_kv(g_rep, "verdict", "%s", ver);
    plat_report_kv_int(g_rep, "final_n", final_n);
    plat_report_kv_dbl(g_rep, "apparent_ways_k50", k50);
    plat_report_kv_int(g_rep, "apparent_ways_k90", (long long)k90);
    plat_report_kv_int(g_rep, "shrink_final_n", ng);
    plat_report_kv_dbl(g_rep, "shrink_retest_evict_pct",
                       have_G ? c_G.evict_pct : -1.0);

    if (!strcmp(ver, "apparent_ways_ramp")) final_n = (int)k90;
    plat_report_say(g_rep, "\n   VERDICT: %s   apparent_ways: 50%% at K~%.1f, "
                    "reliable from K=%llu (1-minimal shrink %s at |G|=%d, "
                    "re-test %.1f%%)\n"
                    "   first_evicting_K=%llu  bucket=%zu  empty=%.1f%%  "
                    "n0(hit %.4f dir %.4f)\n",
                    ver, k50, (unsigned long long)k90,
                    reduced ? (c_G.evict_pct >= 85.0 ? "held" : "did NOT hold")
                            : "not run", ng, have_G ? c_G.evict_pct : 0.0,
                    (unsigned long long)K_ev, nb, empty_pct, n0.hit, n0.dir);

    if (g_out_dir) {
        char p[1024];
        snprintf(p, sizeof p, "%s/summary.md", g_out_dir);
        FILE *f = fopen(p, "w");
        if (f) {
            fprintf(f, "# HitMe setxways (same CHA + same set) reduction\n\n"
                    "spec: doc/specs/done/2026-08-22-hitme-setxways-reduction-ds.zh.md\n\n"
                    "window_base_pa=0x%llx node=%d home_cpu=%d req_cpu=%d\n"
                    "map: base_cha=%d nslice=%d linear=%d (%d/%d random) "
                    "set=PA[%d:%d] source=%s\n"
                    "target: cha=%d set=%u bucket=%zu candidates=%zu victims=%u "
                    "reps=%d chunk=%d\n"
                    "sample_cha_match=%.4f  n0: hit=%.4f dir=%.4f gate=%s\n\n"
                    "**verdict=%s  apparent ways: 50%% at K~%.1f, reliable "
                    "from K=%llu**\n\n"
                    "shrink: |G|=%d, re-test %.1f%% (>=85%% = 1-minimal held)  "
                    "first_evicting_K=%llu\n\n"
                    "| K | evict%% | hit | dir | lookup | lat_ns | cha_share | build_ok%% |\n"
                    "|---|---|---|---|---|---|---|---|\n",
                    (unsigned long long)pa0, g_node, g_home_cpu, g_req_cpu,
                    M.base_cha, M.nslice, M.linear, rok, rtested, set_hi,
                    set_lo, set_src, tcha, tset, nb, n_cand, V, reps,
                    g_sx_chunk, smatch_pct, n0.hit, n0.dir,
                    n0_gate ? "PASS" : "FAIL", ver, k50,
                    (unsigned long long)k90, ng,
                    have_G ? c_G.evict_pct : 0.0,
                    (unsigned long long)K_ev);
            for (int i = 0; i < nlad; i++)
                fprintf(f, "| %llu | %.1f | %.4f | %.4f | %.4f | %.0f | %.3f | %.1f |\n",
                        (unsigned long long)lad[i], cells[i].evict_pct,
                        cells[i].hit, cells[i].dir, cells[i].lookup,
                        cells[i].lat_ns, cells[i].share, cells[i].build_pct);
            fprintf(f, "\ncontrols at K=%zu:\n\n", Kc);
            if (have_noal) fprintf(f, "- %s: evict%%=%.1f hit=%.4f dir=%.4f\n", NA_NAME,
                                   c_noal.evict_pct, c_noal.hit, c_noal.dir);
            if (have_os)   fprintf(f, "- same_cha_other_set (set %u): evict%%=%.1f hit=%.4f dir=%.4f\n",
                                   oset, c_os.evict_pct, c_os.hit, c_os.dir);
            if (have_oc)   fprintf(f, "- same_set_other_cha (cha %d): evict%%=%.1f hit=%.4f dir=%.4f\n",
                                   ocha, c_oc.evict_pct, c_oc.hit, c_oc.dir);
            if (have_G)    fprintf(f, "- final G (|G|=%d): evict%%=%.1f hit=%.4f dir=%.4f\n",
                                   ng, c_G.evict_pct, c_G.hit, c_G.dir);
            fclose(f);
        }
        snprintf(p, sizeof p, "%s/verdict.json", g_out_dir);
        FILE *j = fopen(p, "w");
        if (j) {
            fprintf(j, "{\"mode\": \"hitme_setxways\", \"verdict\": \"%s\", "
                    "\"final_n\": %d, \"first_evicting_K\": %llu, "
                    "\"target_cha\": %d, \"target_set\": %u, "
                    "\"bucket_lines\": %zu, \"sample_cha_match\": %.4f, "
                    "\"apparent_ways_k50\": %.2f, \"apparent_ways_k90\": %llu, "
                    "\"shrink_final_n\": %d, \"shrink_retest_evict_pct\": %.1f, "
                    "\"n0_hit\": %.4f, \"n0_dir\": %.4f, \"n0_gate\": %s, "
                    "\"empty_pct\": %.1f, \"contaminated\": %s}\n",
                    ver, final_n, (unsigned long long)K_ev, tcha, tset, nb,
                    smatch_pct, k50, (unsigned long long)k90, ng,
                    have_G ? c_G.evict_pct : -1.0,
                    n0.hit, n0.dir, n0_gate ? "true" : "false",
                    empty_pct, (!strcmp(ver, "contaminated")) ? "true" : "false");
            fclose(j);
        }
        snprintf(p, sizeof p, "%s/addr_map.txt", g_out_dir);
        plat_addr_map_save(&M, p);
    }

    if (c_tgt) fclose(c_tgt);
    if (c_lad) fclose(c_lad);
    if (c_bch) fclose(c_bch);
    if (c_att) fclose(c_att);
    if (c_fin) fclose(c_fin);
    if (g_sx_csv_reps) { fclose(g_sx_csv_reps); g_sx_csv_reps = NULL; }
    plat_buf_free(&buf);
    return 0;
}

/* ================= Stage E: the HitMe flip-mask class scan ================
 * Design spec: doc/specs/done/2026-08-22-hitme-class-maskscan-ds.zh.md §4.
 *
 * THE QUESTION, AND WHY IT IS PHRASED WITHOUT THE WORD "SET".
 * The setxways run pinned three facts: lines sharing (CHA, PA[16:6]) conflict,
 * moving the candidates to set + 1024 stops the conflict, and moving them to
 * another CHA stops it too. It did NOT pin that the structure HAS sets, nor
 * that its index is PA[16:6] -- that is the LLC/SF index on this die, and
 * reusing it was a hypothesis. So this mode asks the weaker, answerable
 * question: the eviction oracle defines a conflict relation on addresses;
 * which (CHA, PA[16:6]) classes does it merge, and which does it separate?
 *
 * THE ARMS. For a mask m over the 11 set-index bits:
 *   flip  -- victim at tset, candidates at tset ^ m. Conflict survives =>
 *            f(m ^ x) == f(x), i.e. m is in the kernel and those bits are
 *            NOT part of the index. Conflict gone => m separates two classes.
 *   self  -- victim AND candidates both at tset ^ m. It proves that bucket
 *            can build and kill an entry at all, which is what makes a flat
 *            flip arm mean "no conflict" instead of "broken construction".
 *            The evidentiary asymmetry is deliberate and pre-registered: a
 *            kernel verdict needs no self arm (the eviction proves both), a
 *            nonkernel verdict does.
 *
 * WHAT EACH OUTCOME IS WORTH -- also pre-registered, because the two are not
 * symmetric. ANY nonzero kernel mask is a strong result: lines at tset ^ m sit
 * in a DIFFERENT LLC/SF set, so they cannot displace the victim's LLC/SF
 * entry, and an eviction can then only have come from the structure under
 * test => its index is coarser than the SF's, i.e. a separate geometry, and
 * the class count falls out as 2^rank. ALL-nonkernel is weak: it says the
 * partition is at least as fine as PA[16:6] over the masks tested, and cannot
 * separate "its own array, same geometry" from "state parasitic on the SF /
 * directory entry". That is what phase 5's high-K noalloc arm is for, and
 * even it is only strong in one direction (see the summary it writes).
 *
 * THE LEFTOVER TRAP, MASKSCAN EDITION. Every trial resets EVERY line every
 * bucket touched so far, not just its own group's. With one bucket that was
 * hygiene; with ninety it is the difference between a measurement and an
 * artefact, and the artefact points the wrong way -- a live entry left by the
 * previous arm makes the next arm evict, which turns a nonkernel mask into a
 * kernel one, i.e. it manufactures the STRONG conclusion. Buckets register
 * their lines into the reset set at creation, before any arm can use them.
 *
 * VOCABULARY. Everything this mode prints says "apparent conflict classes".
 * "HitMe set" in any output file is a bug: the oracle sees a conflict
 * relation, and a structure that merely SHARES an index with HitMe produces
 * the same relation.
 */

#define MS_MAX_MASKS   128
#define MS_MAX_BUCKETS 128
#define MS_BUCKET_CAP  256
#define MS_MARGIN      40     /* spare lines above V + K in every bucket    */
#define MS_RESET_CAP   (MS_MAX_BUCKETS * MS_BUCKET_CAP + SX_MAX_BUCKET)
#define MS_RAND_MASKS  16
#define MS_RAND_SEED   UINT64_C(0x9E3779B97F4A7C15)
#define MS_BP2_DEFAULT 0x155  /* alternating bits: shares no bit with 0x400 */

typedef struct {
    uint32_t set;
    size_t  *ids;
    size_t   nb;
    int      thin;            /* fewer than V + K + 8 congruent lines       */
} ms_buk_t;

typedef struct {
    uint32_t       mask;
    int            phase;           /* the phase that first measured it     */
    double         flip_evict, self_evict;
    int            have_self;
    msgf_verdict_t verdict;
    int            bp2_have;
    double         bp2_evict;
    msgf_verdict_t bp2_verdict;
    int            in_kernel;
} ms_mask_t;

static ms_buk_t  ms_bk[MS_MAX_BUCKETS];
static size_t    ms_bk_pool[MS_MAX_BUCKETS][MS_BUCKET_CAP];
static int       ms_nbk;
static ms_mask_t ms_m[MS_MAX_MASKS];
static int       ms_nm;
static size_t    ms_reset[MS_RESET_CAP];
static size_t    ms_n_reset;

/* run-scope context, set once so the helpers keep short signatures */
static struct {
    const plat_addr_map_t *M;
    char     *base;
    uint64_t  pa0;
    size_t    nline;
    int       tcha;
    unsigned  V;
    size_t    K;
    int       gate_slot;
    uint64_t *ticks;
    FILE     *csv_arms, *csv_bcha;
    int       reps, sreps;
    double    empty_pct;
    int       kl_lo, kl_hi;
    int       overflow;        /* a static array ran out => the run is void */
} ms;

/* Enumerate (or return) the bucket at (target_cha, @set) and register its
 * lines in the reset set. Registration happens HERE, at creation, so no arm
 * can ever build on a line the next trial's reset does not clear. */
static ms_buk_t *ms_bucket(uint32_t set)
{
    for (int i = 0; i < ms_nbk; i++)
        if (ms_bk[i].set == set) return &ms_bk[i];
    if (ms_nbk >= MS_MAX_BUCKETS) {
        fprintf(stderr, "maskscan: more than %d buckets -- split the run with "
                "--phases or shrink --mask-list; silently dropping an arm "
                "would make the kernel table look complete when it is not\n",
                MS_MAX_BUCKETS);
        ms.overflow = 1;
        return NULL;
    }
    ms_buk_t *B = &ms_bk[ms_nbk];
    B->set = set;
    B->ids = ms_bk_pool[ms_nbk];
    size_t want = ms.V + ms.K + MS_MARGIN;
    if (want > MS_BUCKET_CAP) want = MS_BUCKET_CAP;
    B->nb = sx_enum(ms.M, ms.pa0, ms.nline, ms.tcha, set, B->ids, want);
    B->thin = (B->nb < ms.V + ms.K + 8);
    if (ms_n_reset + B->nb > MS_RESET_CAP) {
        fprintf(stderr, "maskscan: reset set overflow -- split the run with "
                "--phases\n");
        ms.overflow = 1;
        return NULL;
    }
    for (size_t i = 0; i < B->nb; i++) ms_reset[ms_n_reset++] = B->ids[i];
    ms_nbk++;
    return B;
}

static ms_mask_t *ms_rec(uint32_t mask, int phase)
{
    for (int i = 0; i < ms_nm; i++) if (ms_m[i].mask == mask) return &ms_m[i];
    if (ms_nm >= MS_MAX_MASKS) {
        fprintf(stderr, "maskscan: more than %d masks -- use --mask-list or "
                "--phases\n", MS_MAX_MASKS);
        ms.overflow = 1;
        return NULL;
    }
    ms_mask_t *R = &ms_m[ms_nm++];
    memset(R, 0, sizeof *R);
    R->mask = mask; R->phase = phase;
    R->flip_evict = R->self_evict = R->bp2_evict = -1.0;
    R->verdict = R->bp2_verdict = MSGF_V_N;
    return R;
}

static void ms_row(int phase, const char *arm, uint32_t mask,
                   uint32_t cand_set, uint32_t vict_set, size_t K,
                   const sx_cell_t *C, const char *verdict)
{
    if (ms.csv_arms) {
        fprintf(ms.csv_arms,
                "0,%d,%s,0x%03x,%u,%u,%zu,%d,%.1f,%.1f,%d,%.4f,%lld,%d,%lld,"
                "%lld,%.4f,%.4f,%.4f,%.0f,%s\n",
                phase, arm, mask, cand_set, vict_set, K, C->reps, C->evict_pct,
                ms.empty_pct, C->build_pct >= 50.0, C->share, (long long)C->tgt,
                C->run_cha, (long long)C->run_delta, (long long)C->sync_delta,
                C->lookup, C->hit, C->dir, C->lat_ns, verdict);
        fflush(ms.csv_arms);
    }
    plat_report_csv_row(g_rep,
                        "%d,%s,0x%03x,%u,%zu,%d,%.1f,%d,%.4f,%.4f,%.4f,%s",
                        phase, arm, mask, cand_set, K, C->reps, C->evict_pct,
                        C->build_pct >= 50.0, C->hit, C->dir, C->lookup,
                        verdict);
}

/* one (arm, mask) cell, with the maskscan's (phase, mask) CSV context on */
static void ms_cell(int phase, uint32_t mask, const char *arm,
                    const size_t *gids, size_t K, char **vlist,
                    const step_t *build, int reps, sx_cell_t *C)
{
    g_sx_csv_ctx.use = 1;
    g_sx_csv_ctx.phase = phase;
    g_sx_csv_ctx.mask = mask;
    sx_run_cell(ms.base, ms_reset, ms_n_reset, gids, K, vlist, ms.V, build,
                reps, ms.gate_slot, g_sx_gate, g_sx_chunk, ms.ticks,
                ms.csv_bcha, arm, 0, C);
    g_sx_csv_ctx.use = 0;
}

static void ms_vlist(char **v, const size_t *ids)
{
    for (unsigned i = 0; i < ms.V; i++) v[i] = ms.base + ids[i] * LINE_SIZE;
}

/* The H-E diagnostic (spec §6): when a mask's evict% sits stubbornly between
 * the cuts, walk K over a mini ladder to see whether the threshold moved or
 * whether this really is a probability band (skewed associativity / partial
 * folding). It only ever emits rows -- it never changes a verdict. */
static void ms_kladder(int phase, uint32_t mask, const ms_buk_t *B,
                       char **vict, uint32_t vict_set)
{
    if (ms.kl_hi <= ms.kl_lo) return;
    int step = (ms.kl_hi - ms.kl_lo) / 7;
    if (step < 1) step = 1;
    plat_report_say(g_rep, "     mask 0x%03x: ambiguous -> H-E mini K ladder "
                    "%d..%d\n", mask, ms.kl_lo, ms.kl_hi);
    for (int k = ms.kl_lo; k <= ms.kl_hi; k += step) {
        if ((size_t)k + ms.V > B->nb) break;
        sx_cell_t C;
        ms_cell(phase, mask, "kladder", B->ids + ms.V, (size_t)k, vict,
                HM_ARMS[g_rm_ctx.on ? HM_A_ALLOC_M_REM
                                    : HM_A_ALLOC].build, ms.sreps, &C);
        ms_row(phase, "kladder", mask, B->set, vict_set, (size_t)k, &C,
               "diagnostic");
    }
}

/* Measure one mask against one basepoint and resolve its verdict.
 *
 * The rows are written only AFTER the verdict resolves, so the arms.csv
 * mask_verdict column is never provisional: a flip arm and the self arm that
 * backs it both carry the answer they jointly produced.
 *
 * @reps0 is the entry repetition count (screening for phases 2-4, formal for
 * phase 1). Two things can promote it to the formal count: an evict% at or
 * above the promotion cut (spec §4 phase 2), and a verdict that lands between
 * the cuts (spec §4, "re-run once, then invalid"). */
static msgf_verdict_t ms_run_mask(int phase, const char *arm, uint32_t mask,
                                  uint32_t base_set, char **vict,
                                  uint32_t vict_set, int reps0,
                                  double *flip_out, double *self_out,
                                  int *have_self_out)
{
    const step_t *ALLOC = HM_ARMS[g_rm_ctx.on ? HM_A_ALLOC_M_REM
                                              : HM_A_ALLOC].build;
    uint32_t cset = base_set ^ mask;
    sx_cell_t C, S;
    memset(&C, 0, sizeof C);
    memset(&S, 0, sizeof S);
    if (flip_out) *flip_out = -1.0;
    if (self_out) *self_out = -1.0;
    if (have_self_out) *have_self_out = 0;

    ms_buk_t *B = ms_bucket(cset);
    if (!B) return MSGF_V_N;
    if (B->thin) {
        plat_report_say(g_rep, "     mask 0x%03x: bucket set=%u holds %zu "
                        "lines (< V+K+8) -- thin_bucket, arm INVALID\n",
                        mask, cset, B->nb);
        ms_row(phase, arm, mask, cset, vict_set, ms.K, &C,
               msgf_verdict_name(MSGF_V_THIN_BUCKET));
        return MSGF_V_THIN_BUCKET;
    }
    const size_t *g = B->ids + ms.V;   /* [0,V) stays free as this bucket's
                                        * own victim, so a flip arm can never
                                        * carry the victim it is pressuring */
    int nfull = (reps0 >= ms.reps) ? 1 : 0;
    ms_cell(phase, mask, arm, g, ms.K, vict, ALLOC, reps0, &C);
    if (C.evict_pct >= MSGF_PROMOTE_CUT && !nfull) {
        ms_cell(phase, mask, arm, g, ms.K, vict, ALLOC, ms.reps, &C);
        nfull = 1;
    }
    msgf_verdict_t v = msgf_mask_verdict(C.evict_pct, 0, 0.0);
    if (v == MSGF_V_AMBIGUOUS && nfull < 2) {
        ms_cell(phase, mask, arm, g, ms.K, vict, ALLOC, ms.reps, &C);
        nfull++;
        v = msgf_mask_verdict(C.evict_pct, 0, 0.0);
    }
    if (v == MSGF_V_BUILD_BROKEN) {          /* flat: the self arm must back it */
        char *sv[SX_MAX_VICT];
        ms_vlist(sv, B->ids);
        ms_cell(phase, mask, "self", g, ms.K, sv, ALLOC, ms.sreps, &S);
        v = msgf_mask_verdict(C.evict_pct, 1, S.evict_pct);
        if (self_out) *self_out = S.evict_pct;
        if (have_self_out) *have_self_out = 1;
    }
    if (v == MSGF_V_AMBIGUOUS) {
        v = MSGF_V_INVALID;
        ms_kladder(phase, mask, B, vict, vict_set);
    }
    const char *vn = msgf_verdict_name(v);
    ms_row(phase, arm, mask, cset, vict_set, ms.K, &C, vn);
    if (have_self_out && *have_self_out)
        ms_row(phase, "self", mask, cset, cset, ms.K, &S, vn);
    if (flip_out) *flip_out = C.evict_pct;
    plat_report_say(g_rep, "     %-11s 0x%03x  cand_set=%-5u flip=%5.1f%% "
                    "self=%5.1f%% hit=%.4f dir=%.4f bld=%3.0f%%  %s\n",
                    arm, mask, cset, C.evict_pct,
                    (have_self_out && *have_self_out) ? S.evict_pct : -1.0,
                    C.hit, C.dir, C.build_pct, vn);
    return v;
}

static uint64_t ms_rng = MS_RAND_SEED;
static uint32_t ms_rand32(void)
{
    ms_rng ^= ms_rng << 13; ms_rng ^= ms_rng >> 7; ms_rng ^= ms_rng << 17;
    return (uint32_t)(ms_rng >> 32);
}

static int ms_phase_on(const char *list, int phase)
{
    char want[4];
    snprintf(want, sizeof want, "%d", phase);
    return sx_has(list, want);
}

static int run_hitme_maskscan(void)
{
    /* ---- config ------------------------------------------------------- */
    int set_lo = 6, set_hi = 16;
    const char *set_src = "cli";
    plat_addr_map_t ref;
    int have_ref = 0;
    if (g_sx_map_in) {
        if (plat_addr_map_load(&ref, g_sx_map_in) != 0) {
            fprintf(stderr, "--map-in: cannot read %s\n", g_sx_map_in);
            return 1;
        }
        if (ref.set_lo <= 0 || ref.set_hi < ref.set_lo) {
            fprintf(stderr, "--map-in %s carries no VERIFIED set range "
                    "(set_lo=%d set_hi=%d); pass --set-bits explicitly\n",
                    g_sx_map_in, ref.set_lo, ref.set_hi);
            return 1;
        }
        set_lo = ref.set_lo; set_hi = ref.set_hi; set_src = "map_in";
        have_ref = 1;
    } else if (sscanf(g_sx_setbits, "%d:%d", &set_lo, &set_hi) != 2
               || set_lo < 6 || set_hi < set_lo || set_hi > 29) {
        fprintf(stderr, "--set-bits wants lo:hi inside 6..29 (got %s)\n",
                g_sx_setbits);
        return 1;
    }
    int nbits = set_hi - set_lo + 1;
    if (nbits < 1 || nbits > MSGF_MAX_BITS) {
        fprintf(stderr, "set-index domain is %d bits, outside 1..%d\n",
                nbits, MSGF_MAX_BITS);
        return 1;
    }
    int gate_slot = strcmp(g_sx_wit_evt, "requests_reads") == 0
                  ? SX_W_REQ : SX_W_TOR;
    if (strcmp(g_sx_wit_evt, "requests_reads") && strcmp(g_sx_wit_evt, "tor_ia")) {
        fprintf(stderr, "--build-cha-event must be tor_ia or requests_reads\n");
        return 1;
    }
    unsigned V = (unsigned)g_hm_victims;
    if (V < 1 || V > SX_MAX_VICT) {
        fprintf(stderr, "--victims must be 1..%d (the spec's arms want 1)\n",
                SX_MAX_VICT);
        return 1;
    }
    if (g_ms_k < 1 || g_ms_reps < 1 || g_ms_reps > SX_MAX_REPS
        || g_ms_sreps < 1 || g_ms_sreps > SX_MAX_REPS) {
        fprintf(stderr, "--mask-k >= 1 and --mask-reps/--mask-screen-reps in "
                "1..%d\n", SX_MAX_REPS);
        return 1;
    }
    if ((size_t)V + (size_t)g_ms_k + MS_MARGIN > MS_BUCKET_CAP) {
        fprintf(stderr, "--mask-k %d with --victims %u needs a bucket of %zu "
                "lines, over the %d compiled in (MS_BUCKET_CAP)\n",
                g_ms_k, V, (size_t)V + g_ms_k + MS_MARGIN, MS_BUCKET_CAP);
        return 1;
    }
    int kl_lo = 0, kl_hi = 0;
    if (g_ms_kladder && sscanf(g_ms_kladder, "%d:%d", &kl_lo, &kl_hi) != 2) {
        fprintf(stderr, "--mask-kladder wants lo:hi\n");
        return 1;
    }
    /* the mask set phase 1 sweeps: the single bits by default */
    uint32_t p1[MS_MAX_MASKS];
    int np1 = 0;
    if (g_ms_list) {
        np1 = msgf_parse_masks(g_ms_list, p1, MS_MAX_MASKS, nbits,
                               "--mask-list");
        if (np1 < 0) return 1;
    } else {
        for (int j = 0; j < nbits; j++) p1[np1++] = 1u << j;
    }

    memset(ms_bk, 0, sizeof ms_bk);
    memset(ms_m, 0, sizeof ms_m);
    ms_nbk = ms_nm = 0; ms_n_reset = 0;
    memset(&ms, 0, sizeof ms);
    ms.V = V; ms.K = (size_t)g_ms_k; ms.gate_slot = gate_slot;
    ms.reps = g_ms_reps; ms.sreps = g_ms_sreps;
    ms.kl_lo = kl_lo; ms.kl_hi = kl_hi;

    /* ---- phase 0: the shared window / map / bucket / gate setup -------- */
    static size_t bucket_store[SX_MAX_BUCKET];
    sx_env_t E;
    if (sx_env_open(&E, "maskscan", V, set_lo, set_hi, set_src,
                    &ref, have_ref, bucket_store) != 0)
        return 1;
    ms.M = &E.M; ms.base = E.base; ms.pa0 = E.pa0; ms.nline = E.nline;
    ms.tcha = E.tcha;
    uint32_t tset = E.tset;
    uint32_t nsets = plat_addr_nsets(&E.M);
    uint32_t tset2 = g_ms_bp2 >= 0 ? (uint32_t)g_ms_bp2
                                   : (tset ^ MS_BP2_DEFAULT);
    if (nsets) tset2 &= (nsets - 1);

    /* The two-core ticket line. UNLIKE setxways this cannot also dodge every
     * group's SET -- the maskscan sweeps the set index over the whole domain,
     * so no set is free. A different SLICE is, and that is what both the
     * witness carve-out (per-CHA counters) and the conflict relation itself
     * (established per-CHA by the setxways controls) key on. */
    size_t sync_id = 0;
    for (size_t id = 1; id < E.nline; id++) {
        int c = plat_addr_cha_of(&E.M, E.pa0 + id * LINE_SIZE);
        if (c < 0 || c == E.tcha) continue;
        sync_id = id; break;
    }
    if (!sync_id) {
        fprintf(stderr, "no line available for the sync ticket\n");
        sx_env_close(&E); return 1;
    }
    g_sx_sync_cha  = plat_addr_cha_of(&E.M, E.pa0 + sync_id * LINE_SIZE);
    g_sx_job.tickp = (volatile long *)(E.base + sync_id * LINE_SIZE);
    *g_sx_job.tickp = 0;
    plat_report_say(g_rep, "   two-core ticket line: id=%zu cha=%d set=%u "
                    "(a different SLICE from every group; carved out of the "
                    "witness denominator)\n", sync_id, g_sx_sync_cha,
                    plat_addr_set_of(&E.M, E.pa0 + sync_id * LINE_SIZE));

    /* the main bucket: victims [0,V), candidates [V, n_form) */
    if (E.n_form < V + (size_t)g_ms_k + 8) {
        fprintf(stderr, "main bucket too small (%zu formal lines)\n", E.n_form);
        sx_env_close(&E); return 1;
    }
    if (ms_n_reset + E.nb > MS_RESET_CAP) {
        fprintf(stderr, "reset set overflow on the main bucket\n");
        sx_env_close(&E); return 1;
    }
    for (size_t i = 0; i < E.nb; i++) ms_reset[ms_n_reset++] = E.bucket[i];
    size_t *cand_ids = E.bucket + V;
    size_t  n_cand   = E.n_form - V;

    char    *vmain[SX_MAX_VICT];
    uint64_t ticks[SX_MAX_VICT];
    ms.ticks = ticks;
    ms_vlist(vmain, E.bucket);

    /* ---- CSVs ---------------------------------------------------------- */
    ms.csv_arms = smoke_csv_open(RM_CSV("hitme_maskscan_arms.csv", "hm2_mask.csv"));
    ms.csv_bcha = smoke_csv_open(RM_CSV("hitme_maskscan_build_cha.csv", "hm2_mask_build_cha.csv"));
    FILE *c_kern = smoke_csv_open(RM_CSV("hitme_maskscan_kernel.csv", "hm2_mask_kernel.csv"));
    g_sx_csv_reps = smoke_csv_open(RM_CSV("hitme_maskscan_reps.csv", "hm2_mask_reps.csv"));
    if (ms.csv_arms) fprintf(ms.csv_arms,
        "target_id,phase,arm,mask,cand_set,vict_set,K,reps,evict_pct,"
        "empty_pct,build_cha_pass,target_cha_share,target_cha_delta,"
        "runner_cha,runner_delta,sync_cha_delta,victim_lookup_med_per_op,"
        "victim_hit_med_per_op,victim_dir_med_per_op,victim_lat_med_ns,"
        "mask_verdict\n");
    if (ms.csv_bcha) fprintf(ms.csv_bcha,
        "target_id,phase,arm,mask,K,rep,cha,event_name,delta\n");
    if (g_sx_csv_reps) fprintf(g_sx_csv_reps,
        "phase,mask,target_id,arm,K,rep,lookup,hit,dir,lat_ns,evicted,"
        "entry_dead,build_pass,target_cha_delta,runner_delta,yield,share,"
        "lookup_pkg,hit_pkg\n");
    if (c_kern) fprintf(c_kern,
        "mask,phase_first_seen,flip_evict_pct,self_evict_pct,verdict,"
        "basepoint2_evict_pct,basepoint2_verdict,in_final_kernel\n");
    plat_report_csv_header(g_rep,
        "phase,arm,mask,cand_set,K,reps,evict_pct,build_cha_pass,hit_med,"
        "dir_med,lookup_med,verdict");

    const step_t *ALLOC   = HM_ARMS[g_rm_ctx.on ? HM_A_ALLOC_M_REM
                                                : HM_A_ALLOC].build;
    const step_t *NOALLOC = HM_ARMS[g_rm_ctx.on ? HM_A_LOCAL_ONLY
                                                : HM_A_NOALLOC].build;

    /* ---- phase 0 gates: empty (K=0) + the anchor + the noalloc control -- */
    plat_report_say(g_rep, "\n   phase 0: gates (target cha=%d set=%u, "
                    "basepoint2 set=%u, K=%zu, reps=%d/%d)\n",
                    ms.tcha, tset, tset2, ms.K, ms.reps, ms.sreps);
    sx_cell_t n0;
    ms_cell(0, 0, "empty", cand_ids, 0, vmain, ALLOC, ms.reps, &n0);
    ms.empty_pct = n0.evict_pct;
    int n0_gate = (n0.hit >= 0.85 && n0.dir <= 0.20);
    ms_row(0, "empty", 0, tset, tset, 0, &n0,
           n0_gate ? "n0_ok" : "victim_gate_failed");
    plat_report_say(g_rep, "     empty        K=0     hit=%.4f dir=%.4f "
                    "evict=%.1f%%  victim_n0_gate=%s\n",
                    n0.hit, n0.dir, n0.evict_pct, n0_gate ? "PASS" : "FAIL");

    sx_cell_t anchor;
    ms_cell(0, 0, "anchor", cand_ids, ms.K, vmain, ALLOC, ms.reps, &anchor);
    ms_row(0, "anchor", 0, tset, tset, ms.K, &anchor,
           anchor.evict_pct >= MSGF_KERNEL_CUT ? "anchor_ok" : "anchor_flat");
    plat_report_say(g_rep, "     anchor       m=0x000 evict=%.1f%% hit=%.4f "
                    "dir=%.4f bld=%.0f%% yield=%.3f\n", anchor.evict_pct,
                    anchor.hit, anchor.dir, anchor.build_pct, anchor.yield);

    /* The generic-pressure control at the SAME K the flip arms use. Without
     * it a kernel verdict cannot be told from "any K lines of same-slice
     * remote traffic kill the victim"; setxways ran this at its own K, not at
     * this one. Phase 5's high-K noalloc arms answer a different question. */
    sx_cell_t noal_k;
    char noalarm[24];
    snprintf(noalarm, sizeof noalarm, "noalloc%zu", ms.K);
    ms_cell(0, 0, noalarm, cand_ids, ms.K, vmain, NOALLOC, ms.reps, &noal_k);
    ms_row(0, noalarm, 0, tset, tset, ms.K, &noal_k,
           noal_k.evict_pct >= 50.0 ? "generic_pressure" : "control_ok");
    plat_report_say(g_rep, "     noalloc      K=%zu   evict=%.1f%% hit=%.4f "
                    "dir=%.4f  %s\n", ms.K, noal_k.evict_pct, noal_k.hit,
                    noal_k.dir,
                    noal_k.evict_pct >= 50.0 ? "GENERIC PRESSURE" : "control ok");

    /* ---- phase 1: the single-bit scan ---------------------------------- */
    msgf_basis_t kern;
    msgf_basis_init(&kern);
    int run_ok = (n0_gate && E.smatch_pct >= 0.95
                  && ms.empty_pct <= 5.0
                  && anchor.evict_pct >= MSGF_KERNEL_CUT
                  && anchor.build_pct >= 50.0
                  && noal_k.evict_pct < 50.0);
    if (ms_phase_on(g_ms_phases, 1) && run_ok) {
        plat_report_say(g_rep, "\n   phase 1: single-bit flip scan (%d masks, "
                        "%d reps; self arms at %d)\n", np1, ms.reps, ms.sreps);
        for (int i = 0; i < np1 && !ms.overflow; i++) {
            ms_mask_t *R = ms_rec(p1[i], 1);
            if (!R) break;
            R->verdict = ms_run_mask(1, "flip", p1[i], tset, vmain, tset,
                                     ms.reps, &R->flip_evict, &R->self_evict,
                                     &R->have_self);
            if (R->verdict == MSGF_V_KERNEL) msgf_basis_add(&kern, p1[i]);
        }
    }

    /* ---- phase 2: pairwise XOR (folding + the closure data) ------------ */
    if (ms_phase_on(g_ms_phases, 2) && run_ok && !ms.overflow) {
        uint32_t pairs[MS_MAX_MASKS];
        uint32_t src[MS_MAX_MASKS];
        int ns = 0;
        for (int i = 0; i < ms_nm; i++)
            if (ms_m[i].verdict == MSGF_V_KERNEL
                || ms_m[i].verdict == MSGF_V_NONKERNEL)
                src[ns++] = ms_m[i].mask;
        int npair = msgf_pairs(src, ns, pairs, MS_MAX_MASKS);
        if (npair < 0) {
            plat_report_say(g_rep, "\n   phase 2: %d masks would make more "
                            "pairs than the %d compiled in -- SKIPPED, split "
                            "the run with --mask-list\n", ns, MS_MAX_MASKS);
        } else {
            plat_report_say(g_rep, "\n   phase 2: %d pair XORs (screen %d "
                            "reps, promote at %.0f%%)\n", npair, ms.sreps,
                            MSGF_PROMOTE_CUT);
            for (int i = 0; i < npair && !ms.overflow; i++) {
                if (!pairs[i]) continue;
                int seen = 0;
                for (int j = 0; j < ms_nm; j++)
                    if (ms_m[j].mask == pairs[i]) { seen = 1; break; }
                if (seen) continue;
                ms_mask_t *R = ms_rec(pairs[i], 2);
                if (!R) break;
                R->verdict = ms_run_mask(2, "pairxor", pairs[i], tset, vmain,
                                         tset, ms.sreps, &R->flip_evict,
                                         &R->self_evict, &R->have_self);
                if (R->verdict == MSGF_V_KERNEL) msgf_basis_add(&kern, pairs[i]);
            }
        }
    }

    /* ---- phase 3: random multi-bit masks ------------------------------- */
    if (ms_phase_on(g_ms_phases, 3) && run_ok && !ms.overflow) {
        plat_report_say(g_rep, "\n   phase 3: %d random multi-bit masks "
                        "(screen %d reps, seed 0x%016llx)\n", MS_RAND_MASKS,
                        ms.sreps, (unsigned long long)MS_RAND_SEED);
        int made = 0, guard = 0;
        while (made < MS_RAND_MASKS && guard++ < 4096 && !ms.overflow) {
            uint32_t m = ms_rand32() & ((1u << nbits) - 1u);
            if (__builtin_popcount(m) < 2) continue;
            int seen = 0;
            for (int j = 0; j < ms_nm; j++)
                if (ms_m[j].mask == m) { seen = 1; break; }
            if (seen) continue;
            ms_mask_t *R = ms_rec(m, 3);
            if (!R) break;
            R->verdict = ms_run_mask(3, "random", m, tset, vmain, tset,
                                     ms.sreps, &R->flip_evict, &R->self_evict,
                                     &R->have_self);
            if (R->verdict == MSGF_V_KERNEL) msgf_basis_add(&kern, m);
            made++;
        }
    }

    /* ---- phase 4: the second basepoint --------------------------------- */
    int bp2_valid = 0, bp2_checked = 0, bp2_bad = 0;
    double bp2_anchor_pct = -1.0, bp2_n0_hit = -1.0, bp2_n0_dir = -1.0;
    if (ms_phase_on(g_ms_phases, 4) && run_ok && !ms.overflow) {
        plat_report_say(g_rep, "\n   phase 4: second basepoint set=%u "
                        "(anchor + the phase-1 masks, %d reps)\n",
                        tset2, ms.sreps);
        ms_buk_t *B2 = ms_bucket(tset2);
        if (!B2 || B2->thin) {
            plat_report_say(g_rep, "     basepoint2 bucket set=%u is thin "
                            "(%zu lines) -- phase 4 SKIPPED\n", tset2,
                            B2 ? B2->nb : 0);
        } else {
            char *v2[SX_MAX_VICT];
            ms_vlist(v2, B2->ids);
            sx_cell_t b0, ba;
            ms_cell(4, 0, "empty", B2->ids + ms.V, 0, v2, ALLOC, ms.sreps, &b0);
            bp2_n0_hit = b0.hit; bp2_n0_dir = b0.dir;
            int b0_gate = (b0.hit >= 0.85 && b0.dir <= 0.20);
            ms_row(4, "empty", 0, tset2, tset2, 0, &b0,
                   b0_gate ? "n0_ok" : "victim_gate_failed");
            ms_cell(4, 0, "basepoint2", B2->ids + ms.V, ms.K, v2, ALLOC,
                    ms.reps, &ba);
            bp2_anchor_pct = ba.evict_pct;
            ms_row(4, "basepoint2", 0, tset2, tset2, ms.K, &ba,
                   ba.evict_pct >= MSGF_KERNEL_CUT ? "anchor_ok" : "anchor_flat");
            plat_report_say(g_rep, "     bp2 n0 hit=%.4f dir=%.4f gate=%s; "
                            "bp2 anchor evict=%.1f%%\n", b0.hit, b0.dir,
                            b0_gate ? "PASS" : "FAIL", ba.evict_pct);
            bp2_valid = (b0_gate && ba.evict_pct >= MSGF_KERNEL_CUT
                         && b0.evict_pct <= 5.0);
            if (!bp2_valid)
                plat_report_say(g_rep, "     basepoint2 construction did not "
                                "reproduce the anchor -- phase 4 records its "
                                "rows but does NOT bind basepoint_gate\n");
            for (int i = 0; i < np1 && !ms.overflow; i++) {
                ms_mask_t *R = ms_rec(p1[i], 4);
                if (!R) break;
                double fe = -1.0, se = -1.0;
                int hs = 0;
                R->bp2_verdict = ms_run_mask(4, "basepoint2", p1[i], tset2,
                                             v2, tset2, ms.sreps, &fe, &se, &hs);
                R->bp2_evict = fe; R->bp2_have = 1;
                if (bp2_valid
                    && (R->verdict == MSGF_V_KERNEL
                        || R->verdict == MSGF_V_NONKERNEL)
                    && (R->bp2_verdict == MSGF_V_KERNEL
                        || R->bp2_verdict == MSGF_V_NONKERNEL)) {
                    bp2_checked++;
                    if (R->bp2_verdict != R->verdict) {
                        bp2_bad++;
                        plat_report_say(g_rep, "     [basepoint_gate] mask "
                                        "0x%03x: %s at set %u but %s at set "
                                        "%u\n", p1[i],
                                        msgf_verdict_name(R->verdict), tset,
                                        msgf_verdict_name(R->bp2_verdict),
                                        tset2);
                    }
                }
            }
        }
    }

    /* ---- phase 5: the attribution arms --------------------------------- */
    const char *noal64 = "not_run", *noal384 = "not_run";
    /* v2 DELETES phase 5 (plan Task 7): its high-K noalloc arm exists to ask
     * whether the conflict is parasitic on the home socket's SF/directory
     * entry, and the v2 construction never creates a home-socket SF entry in
     * the first place (spec section 1.3). A half-strong arm answering a
     * question the construction already answers is noise. */
    if (!g_rm_ctx.on && ms_phase_on(g_ms_phases, 5) && run_ok && !ms.overflow) {
        const size_t KS[2] = { 64, 384 };
        plat_report_say(g_rep, "\n   phase 5: high-K noalloc attribution "
                        "(%d reps)\n", ms.reps);
        for (int i = 0; i < 2; i++) {
            char arm[24];
            snprintf(arm, sizeof arm, "noalloc%zu", KS[i]);
            if (KS[i] > n_cand) {
                plat_report_say(g_rep, "     %s: only %zu candidates in the "
                                "bucket -- not run\n", arm, n_cand);
                continue;
            }
            sx_cell_t C;
            ms_cell(5, 0, arm, cand_ids, KS[i], vmain, NOALLOC, ms.reps, &C);
            const char *r = C.evict_pct >= 50.0 ? "died" : "survived";
            ms_row(5, arm, 0, tset, tset, KS[i], &C, r);
            plat_report_say(g_rep, "     %-11s evict=%.1f%% hit=%.4f dir=%.4f"
                            "  victim %s\n", arm, C.evict_pct, C.hit, C.dir, r);
            if (i == 0) noal64 = r; else noal384 = r;
        }
    }

    sx_env_close(&E);
    int dmesg1 = hm_dmesg_foreign();

    /* ---- the kernel, the closure and the verdict ----------------------- */
    uint32_t kmask[MS_MAX_MASKS];
    msgf_verdict_t kver[MS_MAX_MASKS];
    int nk = 0, n_kernel = 0;
    for (int i = 0; i < ms_nm; i++) {
        kmask[nk] = ms_m[i].mask; kver[nk] = ms_m[i].verdict; nk++;
        if (ms_m[i].verdict == MSGF_V_KERNEL) {
            ms_m[i].in_kernel = 1; n_kernel++;
        }
    }
    int bad = -1;
    int closure_ok = msgf_closure_ok(&kern, kmask, kver, nk, &bad);
    if (!closure_ok)
        plat_report_say(g_rep, "\n   [closure_gate] mask 0x%03x reads %s but "
                        "span(kernel) predicts %s -- the partition is not "
                        "XOR-linear over the masks tested\n", kmask[bad],
                        msgf_verdict_name(kver[bad]),
                        msgf_in_span(&kern, kmask[bad]) ? "kernel" : "nonkernel");
    int basepoint_ok = (bp2_bad == 0);
    int rank = msgf_rank(&kern, nbits);
    uint64_t classes = msgf_classes(rank);

    const char *ver;
    if (E.dmesg0 >= 0 && dmesg1 >= 0 && dmesg1 > E.dmesg0) ver = "contaminated";
    else if (E.smatch_pct < 0.95)               ver = "bad_addr_map";
    else if (!n0_gate)                          ver = "victim_gate_failed";
    else if (ms.empty_pct > 5.0)                ver = "empty_noisy";
    else if (noal_k.evict_pct >= 50.0)          ver = "generic_pressure";
    else if (anchor.build_pct < 50.0)           ver = "bad_cha_witness";
    else if (anchor.evict_pct < MSGF_KERNEL_CUT) ver = "flat_same_set";
    else if (ms.overflow)                       ver = "incomplete_mask_set";
    else if (!closure_ok || !basepoint_ok)      ver = "nonlinear_partition";
    else if (n_kernel > 0)                      ver = "separate_geometry";
    else                                        ver = "fine_partition_ambiguous";
    int report_rank = !strcmp(ver, "separate_geometry")
                   || !strcmp(ver, "fine_partition_ambiguous");

    /* ---- the kernel CSV ------------------------------------------------ */
    if (c_kern)
        for (int i = 0; i < ms_nm; i++) {
            const ms_mask_t *R = &ms_m[i];
            fprintf(c_kern, "0x%03x,%d,%.1f,%.1f,%s,%.1f,%s,%d\n",
                    R->mask, R->phase, R->flip_evict, R->self_evict,
                    msgf_verdict_name(R->verdict), R->bp2_evict,
                    R->bp2_have ? msgf_verdict_name(R->bp2_verdict) : "not_run",
                    R->in_kernel);
        }

    /* ---- the report ---------------------------------------------------- */
    plat_report_kv(g_rep, "design_spec",
                   "doc/specs/done/2026-08-22-hitme-class-maskscan-ds.zh.md");
    plat_report_kv(g_rep, "mode", "hitme_maskscan");
    plat_report_kv_int(g_rep, "target_cha", ms.tcha);
    plat_report_kv_int(g_rep, "target_set", (long long)tset);
    plat_report_kv_int(g_rep, "basepoint2_set", (long long)tset2);
    plat_report_kv_int(g_rep, "mask_k", g_ms_k);
    plat_report_kv_int(g_rep, "mask_reps", g_ms_reps);
    plat_report_kv_int(g_rep, "mask_screen_reps", g_ms_sreps);
    plat_report_kv(g_rep, "phases", "%s", g_ms_phases);
    plat_report_kv_int(g_rep, "random_mask_seed", (long long)MS_RAND_SEED);
    plat_report_kv_int(g_rep, "msr_1a4_before_run", E.pf_h);
    plat_report_kv_int(g_rep, "msr_1a4_before_run_req_cpu", E.pf_r);
    plat_report_kv_int(g_rep, "set_index_bits", nbits);
    plat_report_kv(g_rep, "set_bits_source", "%s", set_src);
    plat_report_kv(g_rep, "addr_map_path", "%s",
                   g_sx_map_in ? g_sx_map_in : "(measured in-window)");
    plat_report_kv_int(g_rep, "window_base_pa", (long long)E.pa0);
    plat_report_kv_int(g_rep, "bucket_lines", (long long)E.nb);
    plat_report_kv_int(g_rep, "buckets_enumerated", ms_nbk);
    plat_report_kv_int(g_rep, "reset_lines", (long long)ms_n_reset);
    plat_report_kv_int(g_rep, "sync_ticket_cha", g_sx_sync_cha);
    plat_report_kv_dbl(g_rep, "sample_cha_match", E.smatch_pct);
    plat_report_kv_bool(g_rep, "prefetch_disabled", 1);
    plat_report_kv_dbl(g_rep, "anchor_evict_pct", anchor.evict_pct);
    plat_report_kv_dbl(g_rep, "empty_pct", ms.empty_pct);
    plat_report_kv_int(g_rep, "masks_measured", ms_nm);
    plat_report_kv_int(g_rep, "kernel_masks", n_kernel);
    plat_report_kv_bool(g_rep, "closure_ok", closure_ok);
    plat_report_kv_bool(g_rep, "basepoint_ok", basepoint_ok);
    plat_report_kv_int(g_rep, "basepoint2_masks_compared", bp2_checked);
    plat_report_kv(g_rep, "verdict", "%s", ver);
    if (report_rank) {
        plat_report_kv_int(g_rep, "rank", rank);
        plat_report_kv_int(g_rep, "apparent_classes", (long long)classes);
    }

    plat_report_say(g_rep, "\n   VERDICT: %s\n"
                    "   kernel masks: %d of %d measured; closure=%s "
                    "basepoint=%s (%d masks compared)\n",
                    ver, n_kernel, ms_nm, closure_ok ? "ok" : "BROKEN",
                    basepoint_ok ? "ok" : "BROKEN", bp2_checked);
    if (report_rank && n_kernel > 0)
        plat_report_say(g_rep, "   rank=%d -> %llu APPARENT CONFLICT CLASSES "
                        "over the %d-bit set-index domain\n", rank,
                        (unsigned long long)classes, nbits);
    else if (report_rank)
        plat_report_say(g_rep, "   rank=%d -> AT LEAST %llu apparent conflict "
                        "classes over the %d-bit domain. This is a LOWER "
                        "BOUND, not a count: an empty kernel over the masks "
                        "tested cannot rule out a kernel mask among the ones "
                        "that were not\n", rank, (unsigned long long)classes,
                        nbits);
    else
        plat_report_say(g_rep, "   rank / apparent_classes NOT reported: the "
                        "linearity the model needs was not established\n");
    plat_report_say(g_rep, "   phase 5: noalloc@64 %s, noalloc@384 %s\n",
                    noal64, noal384);

    if (g_out_dir) {
        char p[1024];
        snprintf(p, sizeof p, "%s/summary.md", g_out_dir);
        FILE *f = fopen(p, "w");
        if (f) {
            fprintf(f, "# HitMe conflict-class flip-mask scan\n\n"
                    "spec: doc/specs/done/2026-08-22-hitme-class-maskscan-ds.zh.md\n\n"
                    "The unit below is **apparent conflict classes** -- what the "
                    "eviction oracle's conflict relation distinguishes. It is "
                    "not a count of HitMe sets: a structure that merely shares "
                    "an index with HitMe produces the same relation.\n\n"
                    "window_base_pa=0x%llx node=%d home_cpu=%d req_cpu=%d\n\n"
                    "map: base_cha=%d nslice=%d linear=%d (%d/%d random) "
                    "set=PA[%d:%d] source=%s\n\n"
                    "target: cha=%d set=%u basepoint2_set=%u K=%zu victims=%u "
                    "reps=%d screen_reps=%d chunk=%d\n\n"
                    "buckets=%d reset_lines=%zu sample_cha_match=%.4f "
                    "sync_ticket_cha=%d\n\n"
                    "## Gates\n\n"
                    "| gate | value | verdict |\n|---|---|---|\n"
                    "| victim_n0 | hit=%.4f dir=%.4f | %s |\n"
                    "| empty (K=0) | %.1f%% | %s |\n"
                    "| anchor (m=0x000, K=%zu) | %.1f%% evict, build %.0f%% | %s |\n"
                    "| noalloc at K=%zu | %.1f%% | %s |\n"
                    "| closure | %d masks | %s |\n"
                    "| basepoint2 (set %u) | %d masks compared | %s |\n\n"
                    "**verdict = %s**\n\n",
                    (unsigned long long)E.pa0, g_node, g_home_cpu, g_req_cpu,
                    E.M.base_cha, E.M.nslice, E.M.linear, E.rok, E.rtested,
                    set_hi, set_lo, set_src, ms.tcha, tset, tset2, ms.K, V,
                    ms.reps, ms.sreps, g_sx_chunk, ms_nbk, ms_n_reset,
                    E.smatch_pct, g_sx_sync_cha,
                    n0.hit, n0.dir, n0_gate ? "PASS" : "FAIL",
                    ms.empty_pct, ms.empty_pct <= 5.0 ? "PASS" : "empty_noisy",
                    ms.K, anchor.evict_pct, anchor.build_pct,
                    anchor.evict_pct >= MSGF_KERNEL_CUT ? "PASS" : "flat_same_set",
                    ms.K, noal_k.evict_pct,
                    noal_k.evict_pct < 50.0 ? "PASS" : "generic_pressure",
                    nk, closure_ok ? "PASS" : "nonlinear_partition",
                    tset2, bp2_checked,
                    bp2_valid ? (basepoint_ok ? "PASS" : "nonlinear_partition")
                              : (bp2_anchor_pct < 0.0
                                 ? "not run"
                                 : "not binding (bp2 anchor did not reproduce)"),
                    ver);
            if (report_rank && n_kernel > 0)
                fprintf(f, "rank = %d over an %d-bit set-index domain -> "
                        "**%llu apparent conflict classes**\n\n", rank, nbits,
                        (unsigned long long)classes);
            else if (report_rank)
                fprintf(f, "rank = %d over an %d-bit set-index domain -> "
                        "**at least %llu apparent conflict classes**. Read "
                        "that as the lower bound it is: with an empty kernel "
                        "the partition is at least as fine as `PA[%d:%d]` "
                        "*over the masks tested*, and the untested masks "
                        "cannot be assumed nonkernel.\n\n", rank, nbits,
                        (unsigned long long)classes, set_hi, set_lo);
            else
                fprintf(f, "rank and the class count are NOT reported: the "
                        "XOR-linearity they assume was not established. The "
                        "mask table below is the measurement.\n\n");
            fprintf(f, "## The mask table\n\n"
                    "| mask | phase | flip evict%% | self evict%% | verdict | "
                    "bp2 evict%% | bp2 verdict | in kernel |\n"
                    "|---|---|---|---|---|---|---|---|\n");
            for (int i = 0; i < ms_nm; i++) {
                const ms_mask_t *R = &ms_m[i];
                fprintf(f, "| 0x%03x | %d | %.1f | %.1f | %s | %.1f | %s | %d |\n",
                        R->mask, R->phase, R->flip_evict, R->self_evict,
                        msgf_verdict_name(R->verdict), R->bp2_evict,
                        R->bp2_have ? msgf_verdict_name(R->bp2_verdict)
                                    : "not_run", R->in_kernel);
            }
            fprintf(f, "\n## Attribution (phase 5)\n\n"
                    "- `noalloc` at K=64: victim **%s**\n"
                    "- `noalloc` at K=384: victim **%s**\n\n"
                    "Read with the pre-registered asymmetry: *survived* is "
                    "evidence AGAINST the state living in the snoop filter's "
                    "entry (384 same-set SF allocations did not take the "
                    "victim's), but does not exclude a shared array with a "
                    "replacement policy that protects it. *died* is consistent "
                    "with a parasitic entry AND with an independent array that "
                    "deallocates on an SF back-invalidation, so on its own it "
                    "settles nothing.\n", noal64, noal384);
            fclose(f);
        }
        snprintf(p, sizeof p, "%s/verdict.json", g_out_dir);
        FILE *j = fopen(p, "w");
        if (j) {
            fprintf(j, "{\"mode\": \"hitme_maskscan\", \"design_spec\": "
                    "\"doc/specs/done/2026-08-22-hitme-class-maskscan-ds.zh.md\", "
                    "\"verdict\": \"%s\", \"kernel_masks\": [", ver);
            int first = 1;
            for (int i = 0; i < ms_nm; i++)
                if (ms_m[i].in_kernel) {
                    fprintf(j, "%s\"0x%03x\"", first ? "" : ", ", ms_m[i].mask);
                    first = 0;
                }
            fprintf(j, "], ");
            if (report_rank)
                fprintf(j, "\"rank\": %d, \"apparent_classes\": %llu, ",
                        rank, (unsigned long long)classes);
            else
                fprintf(j, "\"rank\": null, \"apparent_classes\": null, ");
            fprintf(j, "\"closure_ok\": %s, \"basepoint_ok\": %s, "
                    "\"basepoint2_valid\": %s, \"basepoint2_set\": %u, "
                    "\"basepoint2_masks_compared\": %d, "
                    "\"noalloc_k64\": \"%s\", \"noalloc_k384\": \"%s\", "
                    "\"target_cha\": %d, \"target_set\": %u, "
                    "\"set_index_bits\": %d, \"masks_measured\": %d, "
                    "\"anchor_evict_pct\": %.1f, \"empty_pct\": %.1f, "
                    "\"noalloc_at_mask_k_evict_pct\": %.1f, "
                    "\"sample_cha_match\": %.4f, \"n0_hit\": %.4f, "
                    "\"n0_dir\": %.4f, \"bp2_n0_hit\": %.4f, "
                    "\"bp2_n0_dir\": %.4f, \"bp2_anchor_evict_pct\": %.1f, "
                    "\"buckets\": %d, \"contaminated\": %s}\n",
                    closure_ok ? "true" : "false",
                    basepoint_ok ? "true" : "false",
                    bp2_valid ? "true" : "false", tset2, bp2_checked,
                    noal64, noal384, ms.tcha, tset, nbits, ms_nm,
                    anchor.evict_pct, ms.empty_pct, noal_k.evict_pct,
                    E.smatch_pct, n0.hit, n0.dir, bp2_n0_hit, bp2_n0_dir,
                    bp2_anchor_pct, ms_nbk,
                    (!strcmp(ver, "contaminated")) ? "true" : "false");
            fclose(j);
        }
        snprintf(p, sizeof p, "%s/addr_map.txt", g_out_dir);
        plat_addr_map_save(&E.M, p);
    }

    if (ms.csv_arms) fclose(ms.csv_arms);
    if (ms.csv_bcha) fclose(ms.csv_bcha);
    if (c_kern) fclose(c_kern);
    if (g_sx_csv_reps) { fclose(g_sx_csv_reps); g_sx_csv_reps = NULL; }
    return 0;
}

/* ==================== v2: --hitme-remote-m (the mode) =====================
 * Design spec: doc/specs/2026-08-22-hitme-remote-m-oracle-ds.zh.md.
 * Execution sheet: the matching -plan.zh.md.
 *
 * P0 is a GO/NO-GO. Nothing downstream runs until a single remote store is
 * shown to leave a mark in the HitMe cache that a home-socket load can read
 * back -- that is the one genuine unknown in this construction (spec section
 * 10: a remote store certainly LOOKS UP the cache, but "looked up" is not
 * "allocated", and this part has no allocation-side counter to ask).
 */

/* ---- the probe window's slot set (spec section 5.1) ---------------------
 * A CHA box has exactly four counters, and this window needs five things.
 * CLOCKTICKS is the one that goes: at V=1 its sanity bound is nearly vacuous
 * (HM_CLKTK_LIM_V's own comment records legitimate |clktk/op| up to 34.5e3
 * against a 320e3 limit), while SNOOPS_SENT is structural -- a probe of a
 * line no remote socket still holds CANNOT send a snoop, so a row without one
 * is not a measurement of this construction whatever HITME_HIT reads. */
static const slot_t RM_PROBE_SLOTS[NUM_SLOTS] = {
    { "hitme_lkup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },  /* 0x5e/0x03 */
    { "hitme_hit",  CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },  /* 0x5f/0x1f */
    { "dir_lkup",   CHA_EV_DIR_LOOKUP,   0x03,                0 },  /* 0x53/0x03 */
    { "snp_sent",   CHA_EV_SNOOPS_SENT,  SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
};

/* ---- P0.5: the build-window witness candidates -------------------------
 * v1's TOR_INSERTS.IA counted a LOCAL iA-core request, because v1's candidate
 * build started with a home store. v2's build is one REMOTE store arriving at
 * the home CHA over UPI, which is very probably not an iA-class insert at
 * all -- so the event has to be re-calibrated rather than inherited, or every
 * row fails bad_cha_witness for a build that worked (plan Task 4).
 *
 * Three passes of four, because there are four counters and more candidates
 * than that. Pass C is v1's own set, kept so the run can SAY whether
 * TOR_INSERTS.IA really did go dead here instead of assuming it. */
#define RM_WIT_PASSES 3
static const slot_t RM_WIT_A[NUM_SLOTS] = {
    { "tor_ins_all", CHA_EV_TOR_INSERTS,  TOR_UMASK_ALL,
      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
    { "dir_lkup",    CHA_EV_DIR_LOOKUP,   0x03, 0 },
    { "dir_upd",     CHA_EV_DIR_UPDATE,   0x03, 0 },
    { "hitme_lkup_w",CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_WRITE, 0 },
};
static const slot_t RM_WIT_B[NUM_SLOTS] = {
    { "snoop_resp",  CHA_EV_SNOOP_RESP,   0xFF, 0 },
    { "req_rd_rem",  CHA_EV_REQUESTS,     REQUESTS_PMON_UMASK_READS_REMOTE, 0 },
    { "req_inv_rem", CHA_EV_REQUESTS,     REQUESTS_PMON_UMASK_INVITOE_REMOTE, 0 },
    { "tor_ins_rrq", CHA_EV_TOR_INSERTS,  TOR_UMASK_RRQ,
      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
};
static const slot_t *RM_WIT_SETS[RM_WIT_PASSES] = { RM_WIT_A, RM_WIT_B,
                                                    SX_WIT_SLOTS };

/* ---- --rm-probe-snoop: what the probe's snoop actually came back with ----
 * SNOOPS_SENT says a snoop went out; it does NOT say whether the far socket
 * still had the line. That distinction is the whole question for the evict
 * arms: an entry that outlives its holder's eviction is STALE, and the probe
 * then pays a full cross-socket round trip to be told "I don't have it".
 * Latency cannot separate the two (both read ~149 ns on this box), so read
 * the response class instead. Umasks from the SPR uncore PMON guide Table
 * 2-122 (p112): RspI 0x01, RspS 0x02, RspIFwd 0x04, RspSFwd 0x08, RspWb 0x10,
 * RspFwdWb 0x20, RspCnflct 0x40, RspFwd 0x80.
 *
 * Slots 0/1 keep their meaning so the printed `lookup` and `hit` columns
 * still read as themselves; slots 2/3 replace dir/snoops, so in this mode the
 * `dir` column is FORWARD-class responses and the `snoops` column is
 * no-data responses. warm_m_rem and local_only calibrate the pair inside the
 * same run: the first must show forward ~ 1, the second nothing at all. */
#define RM_SNP_FWD_MASK   (0x04u | 0x08u | 0x20u | 0x80u)
#define RM_SNP_NODATA_MASK (0x01u | 0x02u)
/* Pass 2: RspI vs RspS. The pair above buckets both into "no data", but they
 * mean opposite things -- RspI is "I do not have the line", RspS is "I still
 * have it, clean, and you may take a shared copy without a transfer". Telling
 * a STALE entry from a live clean sharer needs this split. */
static const slot_t RM_PROBE_SLOTS_SNP2[NUM_SLOTS] = {
    { "hitme_lkup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    { "hitme_hit",  CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },
    { "snp_rspi",   CHA_EV_SNOOP_RESP,   0x01,                0 },
    { "snp_rsps",   CHA_EV_SNOOP_RESP,   0x02,                0 },
};
static const slot_t RM_PROBE_SLOTS_SNP[NUM_SLOTS] = {
    { "hitme_lkup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY,  0 },
    { "hitme_hit",  CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,     0 },
    { "snp_fwd",    CHA_EV_SNOOP_RESP,   RM_SNP_FWD_MASK,      0 },
    { "snp_nodata", CHA_EV_SNOOP_RESP,   RM_SNP_NODATA_MASK,   0 },
};

/* The set the run uses once P0.5 has chosen. Slot 0 is the chosen event (the
 * gate reads gate_slot 0); 1..3 are fixed supporting diagnostics so the
 * per-CHA CSV can still say whether a failed gate was spread or a dead
 * event. */
static slot_t      g_rm_wit[NUM_SLOTS];
static const char *g_rm_wit_name[NUM_SLOTS];

static double rm_absd(double v) { return v < 0.0 ? -v : v; }

static int rm_phase_on(const char *list, const char *ph)
{
    return sx_has(list, ph);
}

/* "32,33,34,35" -> cpus, all of which must be on the far package and none of
 * which may be the victim's dedicated holder (g_req_cpu). */
static int rm_parse_holders(const char *sel, int *out, int max)
{
    int far_pkg = 1 - g_home_pkg, n = 0;
    if (!sel) {                     /* default: the far package's cpus after
                                     * g_req_cpu, which holds the victim */
        for (int c = 0; c < PLAT_CHA_MAX * 4 && n < 4; c++) {
            if (plat_cpu_pkg(c) != far_pkg || c == g_req_cpu) continue;
            out[n++] = c;
        }
        return n ? n : -1;
    }
    char *copy = strdup(sel);
    if (!copy) return -1;
    for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
        char *end = NULL;
        long v = strtol(tok, &end, 0);
        if (!end || *end || v < 0) {
            fprintf(stderr, "--holder-cpus: bad entry '%s'\n", tok);
            free(copy); return -1;
        }
        if (n >= max) {
            fprintf(stderr, "--holder-cpus: at most %d cpus\n", max);
            free(copy); return -1;
        }
        if (plat_cpu_pkg((int)v) != far_pkg) {
            fprintf(stderr, "--holder-cpus: cpu%ld is on package %d, but the "
                    "holders must be on the FAR package (%d) -- a holder on "
                    "the home socket builds no remote-holder directory entry "
                    "at all\n", v, plat_cpu_pkg((int)v), far_pkg);
            free(copy); return -1;
        }
        if ((int)v == g_req_cpu) {
            fprintf(stderr, "--holder-cpus: cpu%ld is the VICTIM's dedicated "
                    "holder (--req-cpu). Sharing it would let the candidates' "
                    "L2-set pressure evict the victim's own M copy, which "
                    "reads as an eviction by the structure under test\n", v);
            free(copy); return -1;
        }
        out[n++] = (int)v;
    }
    free(copy);
    return n ? n : -1;
}

/* ---- the frozen CSV writers (spec section 7) ---------------------------- */
static void rm_gates_row(FILE *f, const char *phase, const char *arm,
                         const sx_cell_t *C, const char *gate,
                         const char *verdict)
{
    if (!f) return;
    fprintf(f, "%s,%s,%d,%.4f,%.4f,%.4f,%.4f,%.0f,%s,%s\n",
            phase, arm, C->reps, C->lookup, C->hit, C->dir, C->snp,
            C->lat_ns, gate, verdict);
    fflush(f);
}

/* ---- P0: the go/no-go gates -------------------------------------------- */
typedef struct {
    sx_cell_t   c[RM_A_N];
    int         pass[RM_A_N];
    const char *verdict;         /* NULL = P0 passed                        */
} rm_p0_t;

static void rm_run_p0(sx_env_t *E, const size_t *reset_ids, size_t n_reset,
                      char **vlist, unsigned V, int reps, uint64_t *ticks,
                      FILE *csv_gates, FILE *csv_bcha, rm_p0_t *R)
{
    memset(R, 0, sizeof *R);
    plat_report_say(g_rep, "\n== P0: construction gates (go/no-go), %d reps "
                    "each ==\n", reps);
    plat_report_say(g_rep, "   %-15s %8s %8s %8s %8s %9s  %s\n",
                    "arm", "lookup", "hit", "dir", "snoops", "lat_ns", "gate");
    if (g_rm_snpdiag2)
        plat_report_say(g_rep, "   [--rm-probe-snoop2] the `dir` column is "
                        "RspI (far socket does NOT hold it) and `snoops` is "
                        "RspS (it holds a clean shared copy). Gate verdicts "
                        "below are NOT meaningful in this mode.\n");
    else if (g_rm_snpdiag)
        plat_report_say(g_rep, "   [--rm-probe-snoop] the `dir` column is "
                        "FORWARD-class snoop responses and `snoops` is "
                        "no-data (RspI/RspS). Gate verdicts below are NOT "
                        "meaningful in this mode.\n");
    for (int a = 0; a < RM_A_N; a++) {
        g_rm_ctx.vict_build      = RM_ARMS[a].build;
        /* the row-level snoop gate reads slot 3, which is no longer
         * SNOOPS_SENT here -- keeping it would void every row whose holder
         * really did forward */
        g_rm_ctx.vict_has_holder = g_rm_snpdiag ? 0 : RM_ARMS[a].has_holder;
        sx_run_cell(E->base, reset_ids, n_reset, E->bucket, 0, vlist, V,
                    HM_ARMS[HM_A_ALLOC_M_REM].build, reps, 0, g_sx_gate,
                    g_sx_chunk, ticks, csv_bcha, RM_ARMS[a].name, 0, &R->c[a]);
        sx_cell_t *C = &R->c[a];
        const char *gate;
        switch (a) {
        case RM_A_WARM:
            R->pass[a] = (C->lookup >= 0.50 && C->hit >= 0.85 && C->dir <= 0.20);
            gate = "remote_alloc_gate";
            break;
        case RM_A_LOCAL:
            R->pass[a] = (C->lookup <= 0.20);
            gate = "oracle_specificity_gate";
            break;
        case RM_A_KILL:
            R->pass[a] = (C->hit <= 0.15 && C->dir >= 0.80);
            gate = "kill_gate";
            break;
        default:                       /* diagnostics: reported, never gated */
            R->pass[a] = (C->hit >= 0.85);
            gate = "diagnostic";
            break;
        }
        /* warm_m_rem_nofwd's polarity is inverted -- hit ~0 is its EXPECTED
         * reading, and a hit there is the surprise. Report it that way so a
         * reader does not see "no alloc" and think something broke. */
        plat_report_say(g_rep, "   %-15s %8.4f %8.4f %8.4f %8.4f %9.0f  %s %s\n",
                        RM_ARMS[a].name, C->lookup, C->hit, C->dir, C->snp,
                        C->lat_ns, gate,
                        a == RM_A_NOFWD
                            ? (R->pass[a] ? "(alloc seen -- UNEXPECTED)"
                                          : "(no alloc, as expected)")
                        : a >= RM_A_GATE_N
                            ? (R->pass[a] ? "(alloc seen)" : "(no alloc)")
                            : (R->pass[a] ? "PASS" : "FAIL"));
        plat_report_say(g_rep, "                expect: %s\n", RM_ARMS[a].expect);
        rm_gates_row(csv_gates, a >= RM_A_GATE_N ? "P0-diag" : "P0",
                     RM_ARMS[a].name, C, gate,
                     a == RM_A_NOFWD
                         ? (R->pass[a] ? "alloc_seen_unexpected"
                                       : "no_alloc_as_expected")
                     : a >= RM_A_GATE_N
                         ? (R->pass[a] ? "alloc_seen" : "no_alloc")
                         : (R->pass[a] ? "pass" : "fail"));
    }
    /* the warm arm's snoop count is not a gate but it IS a fact the rest of
     * the run leans on -- report it loudly if it is missing */
    if (R->pass[RM_A_WARM] && R->c[RM_A_WARM].snp < 0.50)
        plat_report_say(g_rep, "   [WARN] warm_m_rem passed its counter gate "
                        "with SNOOPS_SENT=%.4f/op (<0.5). Every formal row "
                        "will be voided by the row-level snoop gate.\n",
                        R->c[RM_A_WARM].snp);
    if (!R->pass[RM_A_WARM]) {
        plat_report_say(g_rep, "\n   remote_alloc_gate FAILED. The two "
                        "diagnostics above say which kind of failure it is:\n"
                        "     warm_l_fwd_ctl hit=%.4f  -- the oracle/window/"
                        "probe path (v1 build through v2's probe)\n"
                        "     warm_m_rem_nofwd hit=%.4f  -- v2.0's "
                        "construction, whose EXPECTED reading is ~0\n"
                        "   If the first is ~1 the instrument is fine and the "
                        "problem is in the construction. v2.1 already routes "
                        "the remote RFO through a forward, so a failure here "
                        "is spec section 6 H-D2 -- a decision for a human, "
                        "not for this run.\n",
                        R->c[RM_A_FWD_CTL].hit, R->c[RM_A_NOFWD].hit);
    }
    if      (!R->pass[RM_A_WARM])  R->verdict = "remote_store_no_alloc";
    else if (!R->pass[RM_A_LOCAL]) R->verdict = "oracle_not_specific";
    else if (!R->pass[RM_A_KILL])  R->verdict = "no_kill_control";
}

/* ---- P0.5: which CHA event witnesses a REMOTE-store build? -------------- */
typedef struct {
    char   ev[RM_WIT_PASSES * NUM_SLOTS][24];
    double yield[RM_WIT_PASSES * NUM_SLOTS];
    int64_t tgt[RM_WIT_PASSES * NUM_SLOTS], run[RM_WIT_PASSES * NUM_SLOTS];
    int    run_cha[RM_WIT_PASSES * NUM_SLOTS];
    int    pass[RM_WIT_PASSES * NUM_SLOTS];
    int    n, best;
} rm_wit_cal_t;

static int rm_run_p05(sx_env_t *E, const size_t *reset_ids, size_t n_reset,
                      size_t K, FILE *csv_wit, FILE *csv_bcha,
                      rm_wit_cal_t *W)
{
    memset(W, 0, sizeof *W);
    W->best = -1;
    plat_report_say(g_rep, "\n== P0.5: build-window witness calibration at "
                    "K=%zu ==\n", K);
    plat_report_say(g_rep, "   %-14s %10s %8s %10s %8s  %s\n", "event",
                    "tgt_delta", "yield", "runner_cha", "run_dlt", "gate");
    if (csv_wit)
        fprintf(csv_wit, "phase,event,K,target_cha,target_cha_delta,"
                "per_line_yield,runner_cha,runner_delta,gate,verdict\n");

    const size_t *gids = E->bucket;
    int nrep = g_rm_wit_reps < 1 ? 1
             : (g_rm_wit_reps > SX_MAX_REPS ? SX_MAX_REPS : g_rm_wit_reps);
    for (int pass = 0; pass < RM_WIT_PASSES; pass++) {
        /* point the witness at this candidate set and build @nrep times.
         * ONE build is not a calibration: the first two P0.5 runs on this rig
         * disagreed by the entire range on tor_ins_ia, dir_lkup and
         * snoop_resp (0 vs ~K), because a WORK-IDLE delta over a single
         * 32-line window sits inside this box's ambient. The median over
         * independent builds is what the gate reads. */
        static slot_t tmp[NUM_SLOTS];
        memcpy(tmp, RM_WIT_SETS[pass], sizeof tmp);
        g_rm_ctx.wit_slots = tmp;
        static double tv[NUM_SLOTS][SX_MAX_REPS], rv[NUM_SLOTS][SX_MAX_REPS];
        int rc_seen[NUM_SLOTS];
        memset(rc_seen, 0xFF, sizeof rc_seen);
        for (int r = 0; r < nrep; r++) {
            sx_wit_t w;
            sx_reset_lines(E->base, reset_ids, n_reset);
            sx_build_witnessed(E->base, gids, K,
                               HM_ARMS[HM_A_ALLOC_M_REM].build,
                               (unsigned)(pass * 16 + r), 0, g_sx_gate,
                               g_sx_chunk, &w);
            for (int e = 0; e < NUM_SLOTS; e++) {
                int64_t t = w.d[E->tcha][e] > 0 ? w.d[E->tcha][e] : 0;
                int64_t run = 0; int rcha = -1;
                for (int c = 0; c < PLAT_CHA_MAX; c++) {
                    if (c == E->tcha) continue;
                    if (w.d[c][e] > run) { run = w.d[c][e]; rcha = c; }
                }
                tv[e][r] = (double)t; rv[e][r] = (double)run;
                if (rcha >= 0) rc_seen[e] = rcha;
                if (csv_bcha)
                    for (int c = 0; c < PLAT_CHA_MAX; c++)
                        if (w.d[c][e])
                            fprintf(csv_bcha, "0,P0.5,witness_cal,0x000,%zu,"
                                    "%d,%d,%s,%lld\n", K, pass * 16 + r, c,
                                    RM_WIT_SETS[pass][e].name,
                                    (long long)w.d[c][e]);
            }
        }
        for (int e = 0; e < NUM_SLOTS; e++) {
            int i = W->n++;
            snprintf(W->ev[i], sizeof W->ev[i], "%s", RM_WIT_SETS[pass][e].name);
            int64_t tgt = (int64_t)(sx_med(tv[e], nrep) + 0.5);
            int64_t run = (int64_t)(sx_med(rv[e], nrep) + 0.5);
            int     rcha = rc_seen[e];
            W->tgt[i] = tgt; W->run[i] = run; W->run_cha[i] = rcha;
            W->yield[i] = K ? (double)tgt / (double)K : 0.0;
            /* setxways ds section 4.3 as revised: per-line yield >= 0.80 and
             * 4x dominance over the loudest other slice. */
            W->pass[i] = (W->yield[i] >= 0.80)
                      && ((double)run <= 0.25 * (double)tgt + 3.0);
            plat_report_say(g_rep, "   %-14s %10lld %8.3f %10d %8lld  %s\n",
                            W->ev[i], (long long)tgt, W->yield[i], rcha,
                            (long long)run, W->pass[i] ? "PASS" : "-");
            if (csv_wit)
                fprintf(csv_wit, "P0.5,%s,%zu,%d,%lld,%.4f,%d,%lld,"
                        "build_witness_gate,%s\n", W->ev[i], K, E->tcha,
                        (long long)tgt, W->yield[i], rcha, (long long)run,
                        W->pass[i] ? "pass" : "fail");
            /* Prefer the candidate closest to one insert per line; break the
             * (common) exact tie at 1.000 on DOMINANCE over the loudest other
             * slice. The tie is not hypothetical: the first calibration had
             * dir_lkup, dir_upd and tor_ins_rrq all at exactly 32/32, and
             * their runner deltas differed by 40%. Lower runner = less of the
             * gate's margin spent on ambient. */
            double dy   = rm_absd(W->yield[i] - 1.0);
            double dom  = tgt > 0 ? (double)run / (double)tgt : 1e9;
            double bdy  = W->best < 0 ? 1e9 : rm_absd(W->yield[W->best] - 1.0);
            double bdom = W->best < 0 ? 1e9
                        : (W->tgt[W->best] > 0
                           ? (double)W->run[W->best] / (double)W->tgt[W->best]
                           : 1e9);
            if (W->pass[i] && (dy < bdy - 1e-9
                               || (rm_absd(dy - bdy) <= 1e-9 && dom < bdom)))
                W->best = i;
        }
    }
    g_rm_ctx.wit_slots = NULL;
    if (W->best < 0) {
        plat_report_say(g_rep, "   [FAIL] build_witness_gate: no candidate "
                        "event gives a per-line yield -- the K ladder is NOT "
                        "allowed to run (spec section 4 P0.5)\n");
        return 1;
    }
    plat_report_say(g_rep, "   chosen build_cha_event = %s (per-line yield "
                    "%.3f, target delta %lld vs runner %lld)\n",
                    W->ev[W->best], W->yield[W->best],
                    (long long)W->tgt[W->best], (long long)W->run[W->best]);
    /* freeze it into the run's witness slot set: slot 0 = the winner, 1..3 =
     * fixed diagnostics so a later failure is still readable */
    int pass_i = W->best / NUM_SLOTS, slot_i = W->best % NUM_SLOTS;
    g_rm_wit[0] = RM_WIT_SETS[pass_i][slot_i];
    g_rm_wit[1] = (slot_t){ "dir_lkup",   CHA_EV_DIR_LOOKUP,   0x03, 0 };
    g_rm_wit[2] = (slot_t){ "hitme_lkup", CHA_EV_HITME_LOOKUP,
                            UM_HITME_LOOKUP_ANY, 0 };
    g_rm_wit[3] = (slot_t){ "snoop_resp", CHA_EV_SNOOP_RESP,   0xFF, 0 };
    for (int e = 0; e < NUM_SLOTS; e++) g_rm_wit_name[e] = g_rm_wit[e].name;
    g_rm_ctx.wit_slots = g_rm_wit;
    for (int e = 0; e < NUM_SLOTS; e++) g_rm_ctx.wit_name[e] = g_rm_wit_name[e];
    return 0;
}

/* ---- P1: the candidate self-oracle (the only allocation-side evidence) -- */
#define RM_MAX_GROUPS 12
typedef struct {
    size_t K;
    int    n_sampled, n_hit, ngrp;
    double alloc_rate;
    size_t goff[RM_MAX_GROUPS];      /* group start, in build order       */
    int    gn[RM_MAX_GROUPS];
    double ghit[RM_MAX_GROUPS];
} rm_alloc_t;

static void rm_run_p1_one(sx_env_t *E, const size_t *reset_ids, size_t n_reset,
                          size_t K, int nsample, uint64_t *ticks,
                          rm_alloc_t *A)
{
    memset(A, 0, sizeof *A);
    A->K = K;
    if (nsample > (int)K) nsample = (int)K;
    if (nsample > SX_MAX_VICT) nsample = SX_MAX_VICT;
    if (nsample < 3) nsample = 3 <= (int)K ? 3 : (int)K;

    const size_t *gids = E->bucket;
    int nrep = g_rm_alloc_reps < 1 ? 1
             : (g_rm_alloc_reps > SX_MAX_REPS ? SX_MAX_REPS : g_rm_alloc_reps);

    /* head / mid / tail by BUILD ORDER, because which end dies says which
     * mechanism is eating the candidates: the tail (newest) points at the
     * dirty-writeback trap of spec section 9.2, the head (oldest) points at
     * capacity replacement.
     *
     * EACH GROUP GETS ITS OWN BUILD. Probing is destructive and it is also
     * PERTURBING: a probe is a home load, so probing the head first drags 8
     * lines of the same (CHA,set) into the home socket before the tail is
     * read. Sharing one build across the three groups makes the tail's
     * reading conditional on the head's probe, which is exactly the kind of
     * order artefact that would fake a head/tail asymmetry. */
    int ng = g_rm_groups < 2 ? 2
           : (g_rm_groups > RM_MAX_GROUPS ? RM_MAX_GROUPS : g_rm_groups);
    if (ng > (int)K) ng = (int)K;
    int per = nsample / ng;
    if (per < 1) per = 1;
    if (per > (int)K / ng) per = (int)K / ng;
    if (per < 1) per = 1;
    A->ngrp = ng;
    /* group g starts at the position that puts the g-th of ng evenly spaced
     * windows across [0, K): g=0 is the OLDEST candidates, g=ng-1 the newest */
    for (int g = 0; g < ng; g++) {
        size_t span = K - (size_t)per;
        A->goff[g] = ng > 1 ? (span * (size_t)g) / (size_t)(ng - 1) : 0;
        A->gn[g]   = per;
    }
    char    *vl[SX_MAX_VICT];
    double   pc[PLAT_CHA_MAX * NUM_SLOTS];
    double   acc[SX_MAX_REPS];
    for (int g = 0; g < ng; g++) {
        for (int r = 0; r < nrep; r++) {
            sx_wit_t w;
            sx_reset_lines(E->base, reset_ids, n_reset);
            sx_build_witnessed(E->base, gids, K,
                               HM_ARMS[HM_A_ALLOC_M_REM].build, (unsigned)r,
                               0, g_sx_gate, g_sx_chunk, &w);
            for (int i = 0; i < A->gn[g]; i++)
                vl[i] = E->base + gids[A->goff[g] + (size_t)i] * LINE_SIZE;
            smoke_pass_t P;
            memset(&P, 0, sizeof P);
            memset(pc, 0, sizeof pc);
            hm_vict_list_probe(vl, (unsigned)A->gn[g], ticks, &P, pc);
            double hit = pc[E->tcha * NUM_SLOTS + 1] / (double)A->gn[g];
            acc[r] = hit < 0.0 ? 0.0 : (hit > 1.0 ? 1.0 : hit);
        }
        double hit = sx_med(acc, nrep);
        A->ghit[g]    = hit;
        A->n_sampled += A->gn[g];
        A->n_hit     += (int)(hit * A->gn[g] + 0.5);
    }
    A->alloc_rate = A->n_sampled ? (double)A->n_hit / A->n_sampled : 0.0;
}

/* ---- P2: the latency channel (spec section 4 P2) ------------------------
 * A HitMe miss costs exactly ONE extra DRAM read (measured: iMC CAS_COUNT.RD
 * 1.00 -> 2.02), and on an idle machine that read is worth 0 ns -- p10, p50
 * and p90 all identical across two independent runs. So the only way to see
 * the hit's benefit in TIME is to make that read expensive, by loading the
 * home socket's memory path with unrelated cold reads.
 *
 * NO CHA PMON RUNS HERE (spec section 9.3). The pressure threads live on the
 * home socket and would flood every CHA window; this phase measures latency
 * and nothing else, and it is deliberately left out of the default phase list
 * so it cannot be folded into a counted run by accident. */
typedef struct {
    volatile int  go, stop;
    int           cpu;
    char         *buf;
    size_t        bytes;
    uint64_t      lines;      /* lines read, for the achieved-GB/s figure   */
    pthread_t     th;
} rm_press_t;

static rm_press_t g_rm_pw[RM_MAX_PRESS];
static int        g_rm_npw;

static void *rm_press_worker(void *p)
{
    rm_press_t *W = (rm_press_t *)p;
    plat_cpu_pin(W->cpu);
    (void)plat_cpu_ramp();
    const size_t N = W->bytes / LINE_SIZE;
    const size_t STRIDE = 131071;          /* prime: defeat the DRAM page   */
    uint64_t sink = 0, n = 0;
    size_t i = (size_t)W->cpu * 4099;
    while (!W->go && !W->stop) _mm_pause();
    while (!W->stop) {
        for (int k = 0; k < 4096 && !W->stop; k++) {
            i = (i + STRIDE) % N;
            sink += *(const volatile uint64_t *)(W->buf + i * LINE_SIZE);
            n++;
        }
    }
    g_evict_sink += sink;
    W->lines = n;
    return NULL;
}

/* One timed probe of the victim, latency only -- no shutter, no counters. */
static uint64_t rm_probe_lat(char *base, char **vlist, unsigned V,
                             uint64_t *ticks)
{
    host_op_result_t r;
    (void)base;
    plat_cpu_pin(g_rm_ctx.probe_cpu);
    for (unsigned i = 0; i < V; i++) {     /* PTE/TLB warm, never the line  */
        char *pg = (char *)((uintptr_t)vlist[i] & ~(uintptr_t)(PAGE_SIZE - 1));
        size_t off = (size_t)((uintptr_t)vlist[i] & (PAGE_SIZE - 1));
        host_load_cacheable((volatile uint64_t *)(pg + ((off + 2048) & 4095)), &r);
    }
    _mm_mfence();
    for (unsigned i = 0; i < V; i++) {
        host_load_cacheable((volatile uint64_t *)vlist[i], &r);
        ticks[i] = r.latency_ticks;
    }
    return V;
}

/* ---- the mode ---------------------------------------------------------- */
static int run_hitme_remote_m(void)
{
    /* ---- resolve the shape --------------------------------------------- */
    int set_lo = 6, set_hi = 16;
    const char *set_src = "cli";
    plat_addr_map_t ref;
    int have_ref = 0;
    if (g_sx_map_in) {
        if (plat_addr_map_load(&ref, g_sx_map_in) != 0) {
            fprintf(stderr, "--map-in: cannot read %s\n", g_sx_map_in);
            return 1;
        }
        if (ref.set_lo <= 0 || ref.set_hi < ref.set_lo) {
            fprintf(stderr, "--map-in %s carries no VERIFIED set range\n",
                    g_sx_map_in);
            return 1;
        }
        set_lo = ref.set_lo; set_hi = ref.set_hi; set_src = "map_in";
        have_ref = 1;
    } else if (sscanf(g_sx_setbits, "%d:%d", &set_lo, &set_hi) != 2
               || set_lo < 6 || set_hi < set_lo || set_hi > 29) {
        fprintf(stderr, "--set-bits wants lo:hi inside 6..29 (got %s)\n",
                g_sx_setbits);
        return 1;
    }
    unsigned V = (unsigned)g_hm_victims;
    if (V < 1 || V > SX_MAX_VICT) {
        fprintf(stderr, "--victims must be 1..%d\n", SX_MAX_VICT); return 1; }
    int reps = g_hm_trials;
    if (reps < 1 || reps > SX_MAX_REPS) {
        fprintf(stderr, "--trials must be 1..%d\n", SX_MAX_REPS); return 1; }

    int holders[RM_MAX_HOLDERS];
    int nholder = rm_parse_holders(g_rm_holders, holders, RM_MAX_HOLDERS);
    if (nholder < 1) return 1;

    uint64_t kal[HM_MAX_SWEEP];
    int nkal = hm_parse_u64_list(g_rm_kalloc, kal, HM_MAX_SWEEP,
                                 "--alloc-ladder");
    if (nkal < 0) return 1;
    uint64_t press[RM_MAX_PRESS];
    int npress = hm_parse_u64_list(g_rm_press, press, RM_MAX_PRESS,
                                   "--dram-press");
    if (npress < 0) return 1;

    /* every arm this mode drives must be one the two-core/holder builder can
     * actually execute -- plan Task 1: validate at the MODE ENTRY so no
     * existing mode can ever reach sx_do_step()'s abort() */
    for (int a = 0; a < RM_A_N; a++) {
        step_t bad = ST_END;
        if (!hb_build_twocore_ok(RM_ARMS[a].build, &bad)) {
            fprintf(stderr, "--hitme-remote-m: arm %s uses build step %s, "
                    "which the holder builder does not implement\n",
                    RM_ARMS[a].name, hb_step_name(bad));
            return 1;
        }
    }
    for (int a = HM_A_N; a < HM_A_ALL_N; a++) {
        step_t bad = ST_END;
        if (!hb_build_twocore_ok(HM_ARMS[a].build, &bad)) {
            fprintf(stderr, "--hitme-remote-m: candidate arm %s uses build "
                    "step %s, which the holder builder does not implement\n",
                    HM_ARMS[a].name, hb_step_name(bad));
            return 1;
        }
    }

    /* ---- arm the v2 context -------------------------------------------- */
    g_rm_ctx.on          = 1;
    g_rm_ctx.probe_cpu   = g_home_cpu;
    if (g_rm_snpdiag2) g_rm_snpdiag = 1;      /* shares the gate-suppression */
    g_rm_ctx.probe_slots = g_rm_snpdiag2 ? RM_PROBE_SLOTS_SNP2
                         : g_rm_snpdiag  ? RM_PROBE_SLOTS_SNP : RM_PROBE_SLOTS;
    g_rm_ctx.nholder     = nholder;
    memcpy(g_rm_ctx.holder, holders, sizeof(int) * (size_t)nholder);
    g_rm_ctx.vict_build      = RM_ARMS[RM_A_WARM].build;
    g_rm_ctx.vict_has_holder = RM_ARMS[RM_A_WARM].has_holder;
    g_sx_sync_cha = -1;      /* v2 has no ticket line to carve out          */

    plat_report_say(g_rep, "\n===== --hitme-remote-m (v2 remote-M "
                    "construction) =====\n"
                    "   spec: doc/specs/2026-08-22-hitme-remote-m-oracle-ds.zh.md\n"
                    "   home node=%d  probe cpu=%d (HOME socket)  victim "
                    "holder cpu=%d\n   candidate holders:", g_node,
                    g_rm_ctx.probe_cpu, g_req_cpu);
    for (int i = 0; i < nholder; i++)
        plat_report_say(g_rep, " %d", holders[i]);
    plat_report_say(g_rep, "  (%d x 16 L2 ways for a bucket that shares "
                    "PA[16:6])\n   phases: %s   victims=%u reps=%d\n",
                    nholder, g_rm_phases, V, reps);

    /* the prefetcher state, RECORDED BEFORE ANYTHING TOUCHES IT (spec
     * section 7: this box currently reads 0x2f on 63 cores and 0xf on cpu0,
     * neither of which is the as-found 0x20 CLAUDE.md documents) */
    long long pf0_home = plat_cpu_prefetch_read(g_home_cpu);
    long long pf0_req  = plat_cpu_prefetch_read(g_req_cpu);
    plat_report_kv_int(g_rep, "msr_1a4_before_run_home", pf0_home);
    plat_report_kv_int(g_rep, "msr_1a4_before_run_req", pf0_req);
    plat_report_say(g_rep, "   msr 0x1a4 as found: home_cpu%d=0x%llx "
                    "req_cpu%d=0x%llx\n", g_home_cpu,
                    (unsigned long long)pf0_home, g_req_cpu,
                    (unsigned long long)pf0_req);

    plat_report_kv(g_rep, "design_spec",
                   "doc/specs/2026-08-22-hitme-remote-m-oracle-ds.zh.md");
    plat_report_kv(g_rep, "construction", "warm_m_rem");
    plat_report_kv_int(g_rep, "probe_cpu", g_rm_ctx.probe_cpu);
    plat_report_kv_int(g_rep, "victim_holder_cpu", g_req_cpu);
    { char b[256]; size_t o = 0;
      for (int i = 0; i < nholder; i++)
          o += (size_t)snprintf(b + o, sizeof b - o, i ? ",%d" : "%d",
                                holders[i]);
      plat_report_kv(g_rep, "holder_cpus", "%s", b); }
    plat_report_kv_dbl(g_rep, "alloc_rate_min", 0.90);
    plat_report_kv(g_rep, "dram_press_levels", "%s", g_rm_press);

    /* ---- the window, the map, the bucket -------------------------------- */
    static size_t bucket_store[SX_MAX_BUCKET];
    sx_env_t E;
    if (sx_env_open(&E, "hitme-remote-m", V, set_lo, set_hi, set_src,
                    &ref, have_ref, bucket_store) != 0)
        return 1;
    /* the holders need their prefetchers off too -- sx_env_open only knows
     * about home_cpu and req_cpu */
    long long pf_hold[RM_MAX_HOLDERS];
    for (int i = 0; i < nholder; i++)
        pf_hold[i] = plat_cpu_prefetch_disable(holders[i]);
    if (rm_pool_start(holders, nholder) != 0) {
        sx_env_close(&E);
        for (int i = 0; i < nholder; i++)
            plat_cpu_prefetch_restore(holders[i], pf_hold[i]);
        return 1;
    }

    size_t   *vict_ids = E.bucket;
    char     *vlist[SX_MAX_VICT];
    uint64_t  ticks[SX_MAX_VICT];
    for (unsigned i = 0; i < V; i++)
        vlist[i] = E.base + vict_ids[i] * LINE_SIZE;

    /* the reset set: every line this mode may touch, so no phase inherits the
     * previous one's live entries */
    static size_t reset_ids[SX_MAX_BUCKET];
    size_t n_reset = 0;
    for (size_t i = 0; i < E.nb; i++) reset_ids[n_reset++] = E.bucket[i];

    FILE *c_gate = smoke_csv_open("hm2_gates.csv");
    FILE *c_wit  = smoke_csv_open("hm2_build_witness.csv");
    FILE *c_alc  = smoke_csv_open("hm2_alloc.csv");
    FILE *c_bch  = smoke_csv_open("hm2_p01_build_cha.csv");
    if (c_gate) fprintf(c_gate, "phase,arm,reps,hitme_lookup_med,hitme_hit_med,"
                        "dir_lookup_med,snoops_sent_med,lat_med_ns,gate,"
                        "verdict\n");
    if (c_bch) fprintf(c_bch, "target_id,phase,arm,mask,K,rep,cha,event_name,"
                       "delta\n");
    if (c_alc) fprintf(c_alc, "K,n_sampled,n_hit,alloc_rate,holder_cpus,"
                       "sample_pos,hitme_hit_med,verdict\n");

    const char *ver = NULL;
    int p0_ok = 0, p05_ok = 0, alloc_ok = 0, p1_ran = 0;
    double alloc_min = -1.0;   /* -1 = P1 did not run; never report it as 1.0 */
    rm_p0_t P0;
    rm_wit_cal_t WC;
    memset(&WC, 0, sizeof WC);

    /* ---- P0 (ALWAYS runs; it is the go/no-go) --------------------------- */
    rm_run_p0(&E, reset_ids, n_reset, vlist, V, reps, ticks, c_gate, c_bch,
              &P0);
    p0_ok = (P0.verdict == NULL);
    if (!p0_ok) {
        ver = P0.verdict;
        plat_report_say(g_rep, "\n   [STOP] P0 verdict %s -- no later phase "
                        "may run (spec section 4 P0). Do NOT patch the "
                        "construction to make this pass; the fallback is "
                        "spec section 6 H-D.\n", ver);
        goto finish;
    }
    /* the victim construction is warm_m_rem for everything below */
    g_rm_ctx.vict_build      = RM_ARMS[RM_A_WARM].build;
    g_rm_ctx.vict_has_holder = RM_ARMS[RM_A_WARM].has_holder;

    /* ---- P0.5 ----------------------------------------------------------- */
    if (rm_phase_on(g_rm_phases, "0.5")) {
        size_t Kc = 32;
        if (Kc > E.n_form - V) Kc = E.n_form - V;
        if (rm_run_p05(&E, reset_ids, n_reset, Kc, c_wit, c_bch, &WC) != 0) {
            ver = "no_build_witness";
            goto finish;
        }
        p05_ok = 1;
        plat_report_kv(g_rep, "build_cha_event", "%s", WC.ev[WC.best]);
        plat_report_kv_dbl(g_rep, "build_cha_yield", WC.yield[WC.best]);
        if (c_gate) fprintf(c_gate, "P0.5,%s,1,0,0,0,0,0,build_witness_gate,"
                            "chosen(yield=%.3f)\n", WC.ev[WC.best],
                            WC.yield[WC.best]);
    } else {
        plat_report_say(g_rep, "\n== P0.5 skipped -- the K ladder will use "
                        "v1's witness event, which may read 0 on a remote "
                        "build ==\n");
    }

    /* ---- P1 ------------------------------------------------------------- */
    if (rm_phase_on(g_rm_phases, "1")) {
        plat_report_say(g_rep, "\n== P1: candidate self-oracle (the ONLY "
                        "allocation-side evidence -- HITME_UPDATE is dead on "
                        "this part) ==\n");
        plat_report_say(g_rep, "   groups are evenly spaced over the candidate "
                        "BUILD ORDER: g0 = oldest, g%d = newest. hit per group "
                        "= fraction of that group still holding an entry.\n",
                        (g_rm_groups < 2 ? 2 : g_rm_groups) - 1);
        plat_report_say(g_rep, "   %-6s %9s %7s %8s   %s\n", "K",
                        "n_sampled", "n_hit", "rate",
                        "per-group hit (oldest -> newest), [start idx]");
        alloc_ok = 1; p1_ran = 1;
        for (int i = 0; i < nkal; i++) {
            size_t K = (size_t)kal[i];
            if (K + V > E.n_form) {
                plat_report_say(g_rep, "   K=%zu exceeds the bucket -- "
                                "stopping the alloc ladder here\n", K);
                break;
            }
            rm_alloc_t A;
            rm_run_p1_one(&E, reset_ids, n_reset, K, g_rm_sample, ticks, &A);
            if (alloc_min < 0.0 || A.alloc_rate < alloc_min)
                alloc_min = A.alloc_rate;
            if (A.alloc_rate < 0.90) alloc_ok = 0;
            plat_report_say(g_rep, "   %-6zu %9d %7d %8.3f  ", K,
                            A.n_sampled, A.n_hit, A.alloc_rate);
            for (int g = 0; g < A.ngrp; g++)
                plat_report_say(g_rep, "%.2f[%zu] ", A.ghit[g], A.goff[g]);
            plat_report_say(g_rep, "%s\n",
                            A.alloc_rate < 0.90 ? "  << below 0.90" : "");
            if (c_alc) {
                char hb[128]; size_t o = 0;
                for (int h = 0; h < nholder; h++)
                    o += (size_t)snprintf(hb + o, sizeof hb - o,
                                          h ? " %d" : "%d", holders[h]);
                for (int g = 0; g < A.ngrp; g++)
                    fprintf(c_alc, "%zu,%d,%d,%.4f,%s,g%d@%zu+%d,%.4f,%s\n",
                            K, A.n_sampled, A.n_hit, A.alloc_rate, hb, g,
                            A.goff[g], A.gn[g], A.ghit[g],
                            A.alloc_rate >= 0.90 ? "ok"
                                                 : "candidate_alloc_loss");
                fflush(c_alc);
            }
        }
        plat_report_kv_dbl(g_rep, "alloc_rate_min_measured", alloc_min);
        if (!alloc_ok)
            plat_report_say(g_rep, "\n   [WARN] alloc_rate fell below 0.90 "
                            "(min %.3f). Add holder cores with --holder-cpus "
                            "and re-run BEFORE reading any flat ladder as a "
                            "result (spec section 9.2). If it will not rise "
                            "with 8 holders the verdict is "
                            "candidate_alloc_loss.\n", alloc_min);
    }

    /* ---- P2: the latency channel (its own window, NO CHA PMON) ---------- */
    if (rm_phase_on(g_rm_phases, "2")) {
        FILE *c_lat = smoke_csv_open("hm2_latency.csv");
        if (c_lat) fprintf(c_lat, "dram_press,press_threads,press_gbs,"
                           "imc_cas_rd,arm,reps,lat_p10_ns,lat_p50_ns,"
                           "lat_p90_ns,delta_p50_ns\n");
        plat_report_say(g_rep, "\n== P2: latency channel under home-socket "
                        "DRAM pressure (NO CHA PMON in this phase) ==\n");
        size_t Kmiss = 0;
        for (int i = nkal - 1; i >= 0; i--)
            if (kal[i] + V <= E.n_form) { Kmiss = (size_t)kal[i]; break; }
        plat_report_say(g_rep, "   hit arm = K=0, miss arm = K=%zu\n", Kmiss);

        size_t pbytes = (size_t)g_rm_press_mb * 1024 * 1024;
        char *pbuf = numa_alloc_onnode(pbytes, g_node);
        if (!pbuf) {
            plat_report_say(g_rep, "   [SKIP] pressure pool alloc failed\n");
        } else {
            plat_cpu_pin(g_home_cpu);
            memset(pbuf, 0x11, pbytes);
            imc_open_all();
            plat_report_say(g_rep, "   %-8s %8s %10s %10s %10s %10s\n",
                            "threads", "GB/s", "hit_p50", "miss_p50",
                            "delta_p50", "cas_rd");
            for (int L = 0; L < npress; L++) {
                int nth = (int)press[L];
                if (nth > RM_MAX_PRESS) nth = RM_MAX_PRESS;
                /* pressure threads on the HOME socket, never on the probe
                 * core and never on a holder */
                g_rm_npw = 0;
                for (int c = 0; c < 256 && g_rm_npw < nth; c++) {
                    if (plat_cpu_pkg(c) != g_home_pkg) continue;
                    if (c == g_home_cpu) continue;
                    rm_press_t *W = &g_rm_pw[g_rm_npw];
                    memset(W, 0, sizeof *W);
                    W->cpu = c; W->buf = pbuf; W->bytes = pbytes;
                    if (pthread_create(&W->th, NULL, rm_press_worker, W) == 0)
                        g_rm_npw++;
                }
                uint64_t im0[IMC_NEV], im1[IMC_NEV];
                imc_snap(im0);
                uint64_t t0 = __rdtsc();
                for (int i = 0; i < g_rm_npw; i++) g_rm_pw[i].go = 1;

                double p[2][3]; size_t Ks[2] = { 0, Kmiss };
                for (int arm = 0; arm < 2; arm++) {
                    static uint64_t all[SX_MAX_REPS * SX_MAX_VICT];
                    unsigned nall = 0;
                    for (int r = 0; r < reps; r++) {
                        sx_reset_lines(E.base, reset_ids, n_reset);
                        rm_vict_run(E.base, vlist, V);
                        if (Ks[arm])
                            rm_cand_build(HM_ARMS[HM_A_ALLOC_M_REM].build,
                                          E.base, E.bucket + V, Ks[arm],
                                          (unsigned)r, g_sx_chunk, 0);
                        rm_probe_lat(E.base, vlist, V, ticks);
                        for (unsigned i = 0; i < V; i++) all[nall++] = ticks[i];
                    }
                    const double qs[3] = { 0.10, 0.50, 0.90 };
                    double qv[3];
                    plat_dist_q_u64(all, nall, qs, qv, 3);
                    for (int k = 0; k < 3; k++)
                        p[arm][k] = (double)host_tsc_to_ns((uint64_t)qv[k]);
                }
                uint64_t dt = __rdtsc() - t0;
                for (int i = 0; i < g_rm_npw; i++) g_rm_pw[i].stop = 1;
                uint64_t nl = 0;
                for (int i = 0; i < g_rm_npw; i++) {
                    pthread_join(g_rm_pw[i].th, NULL);
                    nl += g_rm_pw[i].lines;
                }
                imc_snap(im1);
                double secs = (double)host_tsc_to_ns(dt) / 1e9;
                double gbs = secs > 0 ? (double)nl * LINE_SIZE / secs / 1e9 : 0;
                double cas = (double)dmem(im1[0], im0[0]);
                double d50 = p[1][1] - p[0][1];
                plat_report_say(g_rep, "   %-8d %8.2f %10.0f %10.0f %10.0f "
                                "%10.0f\n", nth, gbs, p[0][1], p[1][1], d50,
                                cas);
                if (c_lat) {
                    fprintf(c_lat, "%d,%d,%.3f,%.0f,hit_K0,%d,%.0f,%.0f,%.0f,"
                            "%.0f\n", L, nth, gbs, cas, reps, p[0][0],
                            p[0][1], p[0][2], 0.0);
                    fprintf(c_lat, "%d,%d,%.3f,%.0f,miss_K%zu,%d,%.0f,%.0f,"
                            "%.0f,%.0f\n", L, nth, gbs, cas, Kmiss, reps,
                            p[1][0], p[1][1], p[1][2], d50);
                    fflush(c_lat);
                }
            }
            numa_free(pbuf, pbytes);
        }
        if (c_lat) fclose(c_lat);
    }

finish:
    /* The pool stays UP: P3 and P4 below run the same v2 construction through
     * run_hitme_setxways() / run_hitme_maskscan(), and those call
     * rm_cand_build() -> rm_pool_run(). It is stopped after them. The pool
     * holds no reference to this phase's window, so closing the env here is
     * safe -- and necessary, because P3 opens its own 1 GiB page and this
     * host has exactly one free. */
    if (c_gate) fclose(c_gate);
    if (c_wit)  fclose(c_wit);
    if (c_alc)  fclose(c_alc);
    if (c_bch)  fclose(c_bch);
    sx_env_close(&E);

    if (!ver) ver = "gates_ok";
    plat_report_kv(g_rep, "verdict", "%s", ver);
    plat_report_kv_bool(g_rep, "p0_pass", p0_ok);
    plat_report_kv_bool(g_rep, "p05_pass", p05_ok);
    plat_report_kv_bool(g_rep, "alloc_rate_pass", alloc_ok);

    /* ---- P3 / P4: the capacity and geometry re-measurements -------------
     * They are the setxways and maskscan runs verbatim, with the v2
     * construction switched in (spec section 4 P3/P4). Each opens its OWN
     * 1 GiB window, so this one must be closed first -- it is, above. */
    int rc = 0;
    if (p0_ok && rm_phase_on(g_rm_phases, "3")) {
        if (p05_ok) g_sx_wit_evt = "rm_calibrated";
        plat_report_say(g_rep, "\n===== P3: capacity ladder (setxways shape, "
                        "v2 construction) =====\n");
        rc |= run_hitme_setxways() ? 1 : 0;
    }
    if (p0_ok && rm_phase_on(g_rm_phases, "4")) {
        plat_report_say(g_rep, "\n===== P4: flip-mask class scan (maskscan "
                        "shape, v2 construction; phase 5 deleted) =====\n");
        rc |= run_hitme_maskscan() ? 1 : 0;
    }
    rm_pool_stop();
    for (int i = 0; i < nholder; i++)
        plat_cpu_prefetch_restore(holders[i], pf_hold[i]);

    if (g_out_dir) {
        char pth[1024];
        snprintf(pth, sizeof pth, "%s/verdict.json", g_out_dir);
        FILE *j = fopen(pth, "w");
        if (j) {
            fprintf(j, "{\"mode\": \"hitme_remote_m\", \"verdict\": \"%s\", "
                    "\"p0_pass\": %s, \"p05_pass\": %s, "
                    "\"build_cha_event\": \"%s\", \"build_cha_yield\": %.4f, "
                    "\"alloc_rate_min\": %.4f, \"alloc_rate_pass\": %s, "
                    "\"warm_hit\": %.4f, \"warm_dir\": %.4f, "
                    "\"warm_lookup\": %.4f, \"warm_snoops\": %.4f, "
                    "\"local_lookup\": %.4f, \"kill_hit\": %.4f, "
                    "\"kill_dir\": %.4f, \"holder_cpus\": %d, "
                    "\"probe_cpu\": %d}\n",
                    ver, p0_ok ? "true" : "false", p05_ok ? "true" : "false",
                    (WC.best >= 0) ? WC.ev[WC.best] : "(not calibrated)",
                    (WC.best >= 0) ? WC.yield[WC.best] : -1.0,
                    alloc_min, alloc_ok ? "true" : "false",
                    P0.c[RM_A_WARM].hit, P0.c[RM_A_WARM].dir,
                    P0.c[RM_A_WARM].lookup, P0.c[RM_A_WARM].snp,
                    P0.c[RM_A_LOCAL].lookup, P0.c[RM_A_KILL].hit,
                    P0.c[RM_A_KILL].dir, nholder, g_rm_ctx.probe_cpu);
            fclose(j);
        }
        snprintf(pth, sizeof pth, "%s/summary.md", g_out_dir);
        FILE *f = fopen(pth, "w");
        if (f) {
            fprintf(f, "# HitMe remote-M construction (v2)\n\n"
                    "spec: doc/specs/2026-08-22-hitme-remote-m-oracle-ds.zh.md\n\n"
                    "node=%d probe_cpu=%d (HOME) victim_holder=%d "
                    "candidate_holders=%d victims=%u reps=%d\n"
                    "msr_1a4_as_found: home=0x%llx req=0x%llx\n\n"
                    "**verdict = %s**\n\n"
                    "## P0 -- construction gates (go/no-go)\n\n"
                    "| arm | lookup | hit | dir | snoops | lat_ns | gate |\n"
                    "|---|---|---|---|---|---|---|\n",
                    g_node, g_rm_ctx.probe_cpu, g_req_cpu, nholder, V, reps,
                    (unsigned long long)pf0_home, (unsigned long long)pf0_req,
                    ver);
            for (int a = 0; a < RM_A_N; a++)
                fprintf(f, "| %s | %.4f | %.4f | %.4f | %.4f | %.0f | %s |\n",
                        RM_ARMS[a].name, P0.c[a].lookup, P0.c[a].hit,
                        P0.c[a].dir, P0.c[a].snp, P0.c[a].lat_ns,
                        a == RM_A_NOFWD
                            ? (P0.pass[a] ? "diagnostic: alloc seen (UNEXPECTED)"
                                          : "diagnostic: no alloc (expected)")
                        : a >= RM_A_GATE_N
                            ? (P0.pass[a] ? "diagnostic: alloc seen"
                                          : "diagnostic: no alloc")
                            : (P0.pass[a] ? "PASS" : "FAIL"));
            if (WC.n) {
                fprintf(f, "\n## P0.5 -- build-window witness calibration\n\n"
                        "| event | target delta | per-line yield | runner | "
                        "gate |\n|---|---|---|---|---|\n");
                for (int i = 0; i < WC.n; i++)
                    fprintf(f, "| %s | %lld | %.3f | cha%d=%lld | %s |\n",
                            WC.ev[i], (long long)WC.tgt[i], WC.yield[i],
                            WC.run_cha[i], (long long)WC.run[i],
                            WC.pass[i] ? "PASS" : "-");
                if (WC.best >= 0)
                    fprintf(f, "\nchosen: **%s** (yield %.3f)\n",
                            WC.ev[WC.best], WC.yield[WC.best]);
            }
            if (p1_ran)
                fprintf(f, "\n## P1 -- candidate self-oracle\n\n"
                        "min alloc_rate over the ladder = %.3f (need >= 0.90 "
                        "before ANY flat ladder counts as a result)\n"
                        "\nSee csv/hm2_alloc.csv for the head/mid/tail split: "
                        "a tail that dies first is the dirty-writeback trap of "
                        "spec section 9.2.\n", alloc_min);
            else
                fprintf(f, "\n## P1 -- candidate self-oracle\n\nnot run "
                        "(phase not selected, or P0 stopped the run)\n");
            fclose(f);
        }
    }
    return rc;
}

/* ================= Stage F: the HitMe SET-COUNT scan =====================
 * Design spec: doc/specs/2026-08-22-hitme-set-count-ds.zh.md.
 * Execution sheet: the matching -plan.zh.md.
 *
 * THE QUESTION. setxways measured how many lines sharing (CHA, PA[16:6])
 * displace a warm entry -- a per-set WAY count. maskscan asked which
 * PA[16:6] classes the conflict relation merges, and answered "none of the
 * 82 masks it could afford to test". Neither gives a CAPACITY, because
 * `entries = ways x sets` and nobody has counted the sets. This mode closes
 * both ends of that interval:
 *
 *   phase A  scans PA[29:17] -- the bits ABOVE the set index that every
 *            earlier bucket happened to hold nearly constant. If any of them
 *            is in the index, the geometry is finer than 2048 classes.
 *   phase B  fills EVERY other PA[16:6] set at once. One arm covers all 2047
 *            masks, including the Hamming-weight >= 3 kernel vectors the
 *            maskscan's 82 samples could not exclude. If nothing else shares
 *            the victim's physical set, the geometry is not coarser either.
 *   phase C  crosses 1 GiB windows for PA[30+], which a single window cannot
 *            reach at all.
 *
 * WHAT IT REPORTS, AND WHAT IT REFUSES TO. `apparent_classes_per_cha`. Not
 * "HitMe sets": the oracle sees a CONFLICT RELATION, and any structure that
 * shares an index with HitMe -- the home socket's local SF above all -- makes
 * the same relation. The attribution belongs to
 * doc/opened_issues/sf_hitme_shared_structure.md. And the product
 * `ways x classes x 64 B` is NOT written anywhere by this code, because it is
 * a capacity counted in conflict relations, not in SRAM.
 *
 * "SURVIVE" MEANS THE VICTIM SURVIVED (was not evicted) here and in the
 * set-count spec. The maskscan spec says "survive" for the opposite thing
 * (the CONFLICT survives), so do not carry a sentence across the two.
 *
 * THE LEFTOVER TRAP, PHASE-B EDITION (spec section 9.1). Every trial resets
 * every line any arm of the run has ever enumerated, and lines are
 * registered AT ENUMERATION, before an arm can build on them. With one
 * bucket that was hygiene; with 2048 x fill_k it is the difference between a
 * measurement and its exact opposite -- a live entry left by the previous arm
 * makes `fill_other_only` evict, which reads as an ALIAS that is not there.
 *
 * AND THE OTHER ONE (spec section 9.2): a fill list that is silently SHORT
 * looks exactly like "no aliasing", i.e. it manufactures the headline result.
 * That is why the enumerator lives in hitme_setcount_enum.c with a unit test,
 * why nothing here is a static array, and why fill_count_gate compares the
 * built count against the planned one in the CSV rather than trusting it.
 */

#define SC_MAX_HIBITS  16
#define SC_MAX_LADDER  32
#define SC_MAX_TGT      8
#define SC_MAX_WIN      8
#define SC_MAX_GROUPS  16
#define SC_ALIVE_CUT  0.85   /* HITME_HIT per op for "this entry is alive"  */

/* one (CHA, set) target: its bucket, its victim, its id in every CSV */
typedef struct {
    int      id;
    int      cha;
    uint32_t set;
    size_t  *bucket;            /* PA-ascending; [0,V) are the victims      */
    size_t   nb, n_form;        /* [n_form, nb) is the sample-gate tail     */
    char    *vlist[SX_MAX_VICT];
    /* the lines no arm may use as candidates: the victims and the tail */
    size_t   excl[SX_MAX_VICT + 64];
    size_t   nexcl;
} sc_tgt_t;

/* run-scope context, set once so the helpers keep short signatures */
static struct {
    char                  *base;
    uint64_t               pa0;
    size_t                 nline;
    const plat_addr_map_t *M;
    int                    nbits;      /* set-index width (11 on this rig) */
    uint32_t               nsets;
    int                    gate_slot;
    unsigned               V;
    uint64_t              *ticks;
    int                    reps, sreps;
    FILE                  *hib, *fill, *orc, *xwin, *bcha;
    /* the cumulative reset registry over the MAIN window */
    size_t                *reset;
    size_t                 nreset, reset_cap;
    unsigned char         *seen;       /* dedup bitmap over [0, nline)      */
    double                 empty_pct;
    int                    oom;        /* an allocation failed => void run  */
    /* --sc-reset-scope arm: the per-TRIAL reset covers only what this arm
     * rebuilds every trial, and the full cumulative registry is replayed ONCE
     * at the arm boundary. See sc_arm_scope(). NULL = the spec's per-trial
     * full reset. */
    const size_t          *trial_reset;
    size_t                 n_trial;
} sc;

/* Scope the per-trial reset to @ids (@n lines) for the arms that follow, and
 * replay the FULL registry once, here, at the arm boundary.
 *
 * WHY THIS EXISTS, MEASURED 2026-08-23. The leftover discipline (spec section
 * 9.1) says every trial must reset every line any arm has ever built --
 * a leftover entry makes the next arm evict, which reads as an alias that is
 * not there. At phase B's scale that reset is 50-82 thousand home loads and
 * CLFLUSHes, ALL ON THE TARGET SLICE, immediately before the counted build.
 * It does not just cost time: it suppresses the allocation being measured.
 * The positive control -- own_k = cliff + 2 candidates in the victim's own
 * set, no cross-set fill at all -- degrades monotonically with the size of
 * the reset that preceded it:
 *
 *     ~1.5 k reset lines (setxways' own control) : 86.7% evict
 *     ~49.6 k (log/hitme_setcount/run1_Bspec_20260823) : 48.4%
 *     ~81.9 k (log/hitme_setcount/run2_Bfix_20260823)  :  6.5%
 *
 * A construction whose positive control dies cannot report a negative
 * result, so the fill arms of those runs say nothing about aliasing.
 *
 * The scope split keeps the protection and drops the cost. Inside one arm
 * every trial rebuilds the SAME lines, so resetting exactly those lines is
 * as strong as resetting everything; what the full registry protects against
 * is the PREVIOUS arm's leftovers, and that is a boundary event, not a
 * per-trial one. */
static void sc_arm_scope(const size_t *ids, size_t n)
{
    sc.trial_reset = ids; sc.n_trial = n;
    if (ids) sx_reset_lines(sc.base, sc.reset, sc.nreset);
}

/* Register lines into the reset set. Called AT ENUMERATION, never at build
 * time -- see the leftover trap in the block comment above. The bitmap makes
 * re-registering a bucket free, which is what lets every phase register
 * whatever it touches without anyone tracking who registered what. */
static void sc_reset_add(const size_t *ids, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        size_t id = ids[i];
        if (id >= sc.nline) continue;
        if (sc.seen[id >> 3] & (1u << (id & 7))) continue;
        if (sc.nreset == sc.reset_cap) {
            size_t cap = sc.reset_cap ? sc.reset_cap * 2 : 4096;
            size_t *q = realloc(sc.reset, cap * sizeof *q);
            if (!q) { sc.oom = 1; return; }
            sc.reset = q; sc.reset_cap = cap;
        }
        sc.seen[id >> 3] |= (uint8_t)(1u << (id & 7));
        sc.reset[sc.nreset++] = id;
    }
}

/* one (arm, group) cell with the setcount CSV context on */
static void sc_cell(const char *tag, int bit, const char *arm, int target_id,
                    const size_t *gids, size_t K, char **vlist,
                    const step_t *build, int reps, int chunk, sx_cell_t *C)
{
    g_sx_csv_ctx.use = 2; g_sx_csv_ctx.tag = tag; g_sx_csv_ctx.bit = bit;
    const size_t *rst = sc.trial_reset ? sc.trial_reset : sc.reset;
    size_t nrst = sc.trial_reset ? sc.n_trial : sc.nreset;
    sx_run_cell(sc.base, rst, nrst, gids, K, vlist, sc.V, build,
                reps, sc.gate_slot, g_sx_gate, chunk, sc.ticks, sc.bcha,
                arm, target_id, C);
    g_sx_csv_ctx.use = 0; g_sx_csv_ctx.tag = NULL; g_sx_csv_ctx.bit = 0;
}

static void sc_hib_row(const char *tag, const sc_tgt_t *T, uint32_t bp_set,
                       int bit, int fold_bit, const char *arm, size_t K,
                       const sx_cell_t *C, const char *verdict)
{
    if (!sc.hib) return;
    fprintf(sc.hib, "%s,%d,%u,%d,%d,%s,%zu,%d,%.1f,%.1f,%d,%lld,%lld,%.4f,"
            "%.4f,%.4f,%.4f,%.0f,%s\n",
            tag, T->id, bp_set, bit, fold_bit, arm, K, C->reps, C->evict_pct,
            sc.empty_pct, C->build_pct >= 50.0, (long long)C->tgt,
            (long long)C->run_delta, C->yield, C->lookup, C->hit, C->dir,
            C->lat_ns, verdict);
    fflush(sc.hib);
    plat_report_csv_row(g_rep, "%s,%d,%s,%zu,%d,%.1f,%d,%.4f,%.4f,%.4f,%s",
                        tag, bit, arm, K, C->reps, C->evict_pct,
                        C->build_pct >= 50.0, C->hit, C->dir, C->lookup,
                        verdict);
}

/* Is @id one of the lines this target keeps out of every candidate list --
 * its victims, and the tail sx_env_open re-probed for the sample gate? */
static int sc_excluded(const sc_tgt_t *T, size_t id)
{
    for (size_t i = 0; i < T->nexcl; i++) if (T->excl[i] == id) return 1;
    return 0;
}

/* half(cha, set, bit, val), minus this target's excluded lines. @bit < 0
 * gives the whole bucket. The enumerator is the unit-tested one; the filter
 * afterwards is what keeps a victim out of the group that is pressuring it
 * and the sample-gate tail out of every formal arm. */
static size_t sc_half(const sc_tgt_t *T, int bit, int val,
                      size_t *out, size_t max)
{
    size_t n = hsc_enum_bit(sc.M, sc.pa0, sc.nline, T->cha, T->set, bit, val,
                            (size_t)-1, out, max);
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (!sc_excluded(T, out[i])) out[k++] = out[i];
    sc_reset_add(out, k);
    return k;
}

/* Build a target descriptor: enumerate its bucket, pick the victims, register
 * everything for reset. @tail is the sample-gate tail size (only the main
 * bucket has one -- the other buckets were never directly probed). */
static int sc_tgt_open(sc_tgt_t *T, int id, int cha, uint32_t set,
                       size_t *store, size_t cap, size_t tail)
{
    memset(T, 0, sizeof *T);
    T->id = id; T->cha = cha; T->set = set; T->bucket = store;
    T->nb = hsc_enum_bit(sc.M, sc.pa0, sc.nline, cha, set, -1, 0,
                         (size_t)-1, store, cap);
    if (T->nb < (size_t)sc.V + (size_t)g_sc_k + 8) return -1;
    T->n_form = T->nb - tail;
    for (unsigned i = 0; i < sc.V; i++) {
        T->vlist[i] = sc.base + store[i] * LINE_SIZE;
        T->excl[T->nexcl++] = store[i];
    }
    for (size_t i = T->n_form; i < T->nb && T->nexcl < sizeof T->excl / sizeof T->excl[0]; i++)
        T->excl[T->nexcl++] = store[i];
    sc_reset_add(store, T->nb);
    return 0;
}

/* the two gates every phase re-runs on its target (spec section 4) */
typedef struct { sx_cell_t n0, anchor; int n0_gate; } sc_gates_t;

static void sc_gates(const char *tag, sc_tgt_t *T, const step_t *ALLOC,
                     sc_gates_t *G)
{
    memset(G, 0, sizeof *G);
    sc_cell(tag, -1, "empty", T->id, T->bucket + sc.V, 0, T->vlist, ALLOC,
            sc.reps, g_sx_chunk, &G->n0);
    sc.empty_pct = G->n0.evict_pct;
    G->n0_gate = (G->n0.hit >= 0.85 && G->n0.dir <= 0.20);
    sc_hib_row(tag, T, T->set, -1, -1, "empty", 0, &G->n0,
               G->n0_gate ? "n0_ok" : "victim_gate_failed");

    sc_cell(tag, -1, "anchor", T->id, T->bucket + sc.V, (size_t)g_sc_k,
            T->vlist, ALLOC, sc.reps, g_sx_chunk, &G->anchor);
    sc_hib_row(tag, T, T->set, -1, -1, "anchor", (size_t)g_sc_k, &G->anchor,
               G->anchor.evict_pct >= HSC_SELF_CUT ? "anchor_ok" : "anchor_flat");
    plat_report_say(g_rep, "     [%s] gates cha=%d set=%u: empty hit=%.4f "
                    "dir=%.4f evict=%.1f%% (%s); anchor K=%d evict=%.1f%% "
                    "yield=%.3f bld=%.0f%%\n", tag, T->cha, T->set,
                    G->n0.hit, G->n0.dir, G->n0.evict_pct,
                    G->n0_gate ? "PASS" : "FAIL", g_sc_k,
                    G->anchor.evict_pct, G->anchor.yield, G->anchor.build_pct);
}

/* ---- phase A: the hi-bit flip scan, PA[29:17] (spec section 4 phase A) ---
 *
 * For each bit b the two arms are built from the SAME bucket, so they share
 * the victim, the slice, the set and the build path. The only difference is
 * which half of PA[b] the candidates come from. That is what makes `self_b`
 * a real positive control rather than a different experiment: if the flip arm
 * is flat and the self arm is not, the bit changed something, and the only
 * thing it can have changed is the index. */
typedef struct {
    int    bit;
    double flip, self;
    size_t n0, n1;
    hsc_bit_verdict_t v;
    int    fold_bit;          /* A2's answer, -1 when not folded / not run  */
    int    split_ok;
} sc_bit_t;

static void sc_phase_a2(sc_tgt_t *T, sc_bit_t *R, size_t *scratch,
                        size_t scap, int set_lo)
{
    /* A2 runs only under a bit_inindex verdict: is b an INDEPENDENT index bit
     * (the class count doubles) or is it XORed into one of the 11 low index
     * bits (the count does not move)? Direction, corrected 2026-08-22: the
     * pair mask {b, i} keeping the conflict -- i.e. EVICTING -- is what says
     * "folded", because flipping both left the index where it was. */
    int v_b = (int)(((sc.pa0 + T->bucket[0] * LINE_SIZE) >> R->bit) & 1);
    plat_report_say(g_rep, "     A2: bit %d is in the index -- testing the 11 "
                    "pair masks (evict = folded into that index bit)\n", R->bit);
    for (int i = set_lo; i <= set_lo + sc.nbits - 1; i++) {
        uint32_t cset = T->set ^ (1u << (i - set_lo));
        size_t n = hsc_enum_bit(sc.M, sc.pa0, sc.nline, T->cha, cset,
                                R->bit, !v_b, (size_t)-1, scratch, scap);
        sc_reset_add(scratch, n);
        if (n < (size_t)g_sc_k) {
            plat_report_say(g_rep, "       pair {%d,%d}: only %zu lines -- "
                            "skipped\n", R->bit, i, n);
            continue;
        }
        sx_cell_t C;
        char arm[32];
        snprintf(arm, sizeof arm, "pair_i%d", i);
        sc_cell("A2", R->bit, arm, T->id, scratch, (size_t)g_sc_k, T->vlist,
                g_sc_alloc, sc.sreps, g_sx_chunk, &C);
        int folded = hsc_fold_says_folded(C.evict_pct);
        sc_hib_row("A2", T, T->set, R->bit, i, arm, (size_t)g_sc_k, &C,
                   folded ? "folded" : "pair_flat");
        plat_report_say(g_rep, "       pair {%d,%d} cand_set=%u evict=%.1f%% "
                        "%s\n", R->bit, i, cset, C.evict_pct,
                        folded ? "FOLDED" : "flat");
        if (folded) { R->fold_bit = i; R->v = HSC_BIT_FOLDED; return; }
    }
    plat_report_say(g_rep, "     A2: no fold found -- bit %d is an "
                    "INDEPENDENT index bit\n", R->bit);
}

/* A0, the safety net that runs FIRST: the same integer K ladder setxways ran
 * as an ascending PA prefix, but drawn RANDOMLY from the bucket. A prefix of
 * 32 lines spans ~62 MiB and therefore only ever flips PA[25:17]; a random
 * draw spans the whole window. Same cliff => no function of the high bits,
 * linear or not, is in the index. A diluted ramp => there is one, and the
 * per-bit scan below is where to look. */
static void sc_phase_a0(sc_tgt_t *T, const uint64_t *lad, int nlad,
                        size_t *scratch, size_t scap, double *out_evict)
{
    size_t n = sc_half(T, -1, 0, scratch, scap);
    if (!n) return;
    hm_rng = g_sc_seed;
    hm_shuffle(scratch, n);
    plat_report_say(g_rep, "\n     A0: random-draw integer K ladder over the "
                    "whole %zu-line bucket (seed 0x%016llx)\n", n,
                    (unsigned long long)g_sc_seed);
    for (int i = 0; i < nlad; i++) {
        size_t K = (size_t)lad[i];
        if (K > n) break;
        sx_cell_t C;
        sc_cell("A0", -1, "rand_hi", T->id, scratch, K, T->vlist,
                g_sc_alloc, sc.reps, g_sx_chunk, &C);
        sc_hib_row("A0", T, T->set, -1, -1, "rand_hi", K, &C,
                   C.evict_pct >= 90.0 ? "evicting" : "keep");
        plat_report_say(g_rep, "       K=%-4zu evict=%5.1f%%  hit=%.4f "
                        "dir=%.4f yield=%.3f bld=%3.0f%%\n", K, C.evict_pct,
                        C.hit, C.dir, C.yield, C.build_pct);
        if (out_evict && i < SC_MAX_LADDER) out_evict[i] = C.evict_pct;
    }
}

/* the per-bit scan itself. Returns h_A (in-index bits that were not folded
 * into an existing one); @amb / @broken count the rows that are not a
 * verdict. */
static int sc_phase_a(const char *tag, sc_tgt_t *T, int lo, int hi, int reps,
                      int with_a2, int set_lo, sc_bit_t *out, int *nout,
                      int *amb, int *broken, int *split_bad)
{
    size_t scap = T->nb + 8;
    size_t *g0 = malloc(scap * sizeof *g0);
    size_t *g1 = malloc(scap * sizeof *g1);
    int h_a = 0;
    *nout = 0;
    if (!g0 || !g1) { sc.oom = 1; free(g0); free(g1); return 0; }

    plat_report_say(g_rep, "\n     %s: hi-bit flip scan PA[%d:%d] (K=%d, "
                    "%d reps per arm)\n", tag, hi, lo, g_sc_k, reps);
    plat_report_say(g_rep, "     %-4s %8s %8s %8s %8s   %s\n",
                    "bit", "flip%", "self%", "n_lo", "n_hi", "verdict");
    for (int b = lo; b <= hi && *nout < SC_MAX_HIBITS; b++) {
        sc_bit_t *R = &out[(*nout)++];
        memset(R, 0, sizeof *R);
        R->bit = b; R->fold_bit = -1; R->flip = R->self = -1.0;

        int v_b = (int)(((sc.pa0 + T->bucket[0] * LINE_SIZE) >> b) & 1);
        R->n0 = sc_half(T, b, v_b,  g0, scap);      /* the victim's half   */
        R->n1 = sc_half(T, b, !v_b, g1, scap);      /* the other half      */

        /* half_split_gate (spec section 5.2/5.3): it verifies BOTH that the
         * hash leaves b free inside this bucket -- otherwise the flip arm has
         * no candidates at all -- and that the map has not drifted. */
        size_t big = R->n0 > R->n1 ? R->n0 : R->n1;
        size_t sml = R->n0 < R->n1 ? R->n0 : R->n1;
        size_t need = (size_t)sc.V + (size_t)g_sc_k + 8;
        R->split_ok = (big && (double)(big - sml) <= 0.10 * (double)big
                       && sml >= need);
        if (!R->split_ok) {
            (*split_bad)++;
            R->v = HSC_BIT_FLIP_BUILD_BROKEN;
            sx_cell_t Z; memset(&Z, 0, sizeof Z);
            sc_hib_row(tag, T, T->set, b, -1, "flip", (size_t)g_sc_k, &Z,
                       "bad_addr_map");
            plat_report_say(g_rep, "     %-4d %8s %8s %8zu %8zu   "
                            "bad_addr_map (half_split_gate)\n", b, "-", "-",
                            R->n0, R->n1);
            continue;
        }

        sx_cell_t F, S;
        sc_cell(tag, b, "flip", T->id, g1, (size_t)g_sc_k, T->vlist,
                g_sc_alloc, reps, g_sx_chunk, &F);
        sc_cell(tag, b, "self", T->id, g0, (size_t)g_sc_k, T->vlist,
                g_sc_alloc, reps, g_sx_chunk, &S);
        R->flip = F.evict_pct; R->self = S.evict_pct;
        R->v = hsc_bit_verdict(R->flip, R->self);

        /* one re-run at full reps before an ambiguous row is accepted --
         * the maskscan's rule, and the same reason: a percentage that lands
         * between the cuts is usually reps, not physics */
        if (R->v == HSC_BIT_AMBIGUOUS && reps < sc.reps) {
            sc_cell(tag, b, "flip", T->id, g1, (size_t)g_sc_k, T->vlist,
                    g_sc_alloc, sc.reps, g_sx_chunk, &F);
            sc_cell(tag, b, "self", T->id, g0, (size_t)g_sc_k, T->vlist,
                    g_sc_alloc, sc.reps, g_sx_chunk, &S);
            R->flip = F.evict_pct; R->self = S.evict_pct;
            R->v = hsc_bit_verdict(R->flip, R->self);
        }

        if (R->v == HSC_BIT_INDEX && with_a2)
            sc_phase_a2(T, R, g1, scap, set_lo);
        if (R->v == HSC_BIT_INDEX)               h_a++;
        else if (R->v == HSC_BIT_AMBIGUOUS)      (*amb)++;
        else if (R->v == HSC_BIT_FLIP_BUILD_BROKEN) (*broken)++;

        sc_hib_row(tag, T, T->set, b, R->fold_bit, "flip", (size_t)g_sc_k, &F,
                   hsc_bit_verdict_name(R->v));
        sc_hib_row(tag, T, T->set, b, R->fold_bit, "self", (size_t)g_sc_k, &S,
                   hsc_bit_verdict_name(R->v));
        plat_report_say(g_rep, "     %-4d %8.1f %8.1f %8zu %8zu   %s%s\n",
                        b, R->flip, R->self, R->n0, R->n1,
                        hsc_bit_verdict_name(R->v),
                        R->fold_bit >= 0 ? " (into an existing index bit)" : "");
    }
    free(g0); free(g1);
    return h_a;
}

/* ---- phase B: complement fill (spec section 4 phase B) -------------------
 *
 * ONE arm covers all 2047 nonzero masks. `fill_other_only` builds fill_k
 * candidates in EVERY PA[16:6] set of the target slice except the victim's
 * own, and leaves the victim's set empty. If any other class shared the
 * victim's physical set, those candidates would displace it; if none does,
 * the victim survives. That is the exhaustive version of the maskscan's 82
 * samples, and it also covers the Hamming-weight >= 3 vectors that scan
 * explicitly could not exclude.
 *
 * THE ORDERING IS THE ARGUMENT (spec section 3.3). The victim is warmed
 * FIRST, then its own set, then everything else. So the victim is the OLDEST
 * entry in the slice, and any shared pool with an LRU-ish or deterministic
 * replacement must reach it first. `fill_other_only` surviving that is what
 * makes "no aliasing" a claim rather than a hope.
 *
 * WHY v1 (alloc_fwd) AND NOT v2.1 (spec section 3.1). A trial builds tens of
 * thousands of candidates. v2.1 leaves them DIRTY in a remote cache; past the
 * holder core's per-set ways they write back, and a remote writeback HITS the
 * HitMe entry it just built (Table 2-86 WBMTOE / WBMTOI_OR_S). v1's
 * candidates end as clean remote E and are dropped silently, which is exactly
 * what the victim's own construction depends on. */
typedef struct {
    size_t  *ids;
    size_t   n;             /* actually built                              */
    size_t   planned;       /* n_sets * fill_k                             */
    int      n_sets;
    int      short_sets;
    int      truncated;
    uint32_t mask, val;
} sc_fill_list_t;

static void sc_fill_free(sc_fill_list_t *F) { free(F->ids); F->ids = NULL; }

static int sc_fill_make(sc_fill_list_t *F, const sc_tgt_t *T, int fill_k,
                        uint32_t mask, uint32_t val)
{
    memset(F, 0, sizeof *F);
    F->mask = mask; F->val = val;
    size_t cap = (size_t)sc.nsets * (size_t)fill_k;
    F->ids = malloc(cap * sizeof *F->ids);
    if (!F->ids) { sc.oom = 1; return -1; }
    hsc_fill_t st;
    if (hsc_enum_all_sets(sc.M, sc.pa0, sc.nline, T->cha, T->set, fill_k,
                          mask, val, F->ids, cap, &st) != 0) {
        sc.oom = 1; sc_fill_free(F); return -1;
    }
    F->n = st.n_lines; F->n_sets = st.n_sets;
    F->short_sets = st.n_sets_short; F->truncated = st.truncated;
    F->planned = (size_t)st.n_sets * (size_t)fill_k;
    sc_reset_add(F->ids, F->n);
    return 0;
}

/* The build chunk a given fill may use (ds section 3.2 / 3.3).
 *
 * --sc-fill-chunk 2048 is only safe because the fill is set-major rotated:
 * across 2047 sets a 2048-line chunk holds ONE line per set, so the home
 * core's per-set private ways are never overrun between the home store and
 * the remote RFO that has to be forwarded from it. That stops being true as
 * soon as the fill covers FEW sets -- the S' ladder's small rungs are exactly
 * that case. At S' = 2 the whole fill is one class, so a 2048 chunk asks the
 * home core to hold 40 lines in one L1d set (12 ways): the first ~28 are gone
 * before their RFO arrives, those requests are served from memory, and per
 * the allocation rule they build NOTHING. Measured that way the rung reported
 * 11.5 live entries per class and it was an artefact of the chunk.
 *
 * So cap the chunk at 8 lines per set in the fill, which is --setx-chunk's
 * rule applied to whatever set count this fill actually has. */
static int sc_fill_chunk_for(const sc_fill_list_t *F, int fill_k)
{
    size_t nsets = (F && fill_k > 0) ? F->n / (size_t)fill_k : 0;
    if (!nsets) return g_sx_chunk;
    long cap = (long)nsets * (long)g_sx_chunk;
    return cap < (long)g_sc_fill_chunk ? (int)cap : g_sc_fill_chunk;
}

static void sc_fill_row(sc_tgt_t *T, const char *arm, const char *cand_arm,
                        const sc_fill_list_t *F, int fill_k, int own_k,
                        double build_ms, const sx_cell_t *C,
                        const char *verdict)
{
    if (!sc.fill) return;
    fprintf(sc.fill, "B,%d,%s,%s,%d,0x%03x,0x%03x,%d,%d,%zu,%zu,%d,%d,%.1f,"
            "%d,%.1f,%d,%lld,%.4f,%.4f,%.4f,%.4f,%s\n",
            T->id, arm, cand_arm, F ? F->n_sets : 0, F ? F->mask : 0u,
            F ? F->val : 0u, fill_k, own_k, F ? F->planned : 0,
            F ? F->n : 0, sc_fill_chunk_for(F, fill_k), g_sx_chunk,
            build_ms, C->reps,
            C->evict_pct, C->build_pct >= 50.0, (long long)C->tgt, C->yield,
            C->lookup, C->hit, C->dir, verdict);
    fflush(sc.fill);
    plat_report_csv_row(g_rep, "B,-1,%s,%zu,%d,%.1f,%d,%.4f,%.4f,%.4f,%s",
                        arm, F ? F->n : 0, C->reps, C->evict_pct,
                        C->build_pct >= 50.0, C->hit, C->dir, C->lookup,
                        verdict);
}

/* Run one fill arm. @own_k lines of the victim's OWN set are built first at
 * --setx-chunk, then @F at --sc-fill-chunk, and both sit inside ONE witness
 * window (g_sc_ctx.pre_*). */
static void sc_fill_arm(sc_tgt_t *T, const char *arm, const sc_fill_list_t *F,
                        int fill_k, int own_k, const step_t *build,
                        const char *cand_arm, int reps, sx_cell_t *C)
{
    g_sc_ctx.pre_base  = sc.base;
    g_sc_ctx.pre_ids   = T->bucket + sc.V;
    g_sc_ctx.pre_k     = (size_t)(own_k > 0 ? own_k : 0);
    g_sc_ctx.pre_chunk = g_sx_chunk;
    uint64_t t0 = __rdtsc();
    sc_cell("B", -1, arm, T->id, F ? F->ids : T->bucket + sc.V,
            F ? F->n : 0, T->vlist, build, reps,
            sc_fill_chunk_for(F, fill_k), C);
    double ms = (double)host_tsc_to_ns(__rdtsc() - t0) / 1e6
              / (double)(reps > 0 ? reps : 1);
    g_sc_ctx.pre_k = 0; g_sc_ctx.pre_ids = NULL; g_sc_ctx.pre_base = NULL;

    /* fill_witness_gate is STRICTER than the shared one (0.9 vs 0.80): at
     * tens of thousands of lines the ambient that forces the loose bound at
     * K=28 is numerically irrelevant, so a yield below 0.9 here really is a
     * build that did not land where it was aimed. */
    const char *v = F && (F->truncated || F->short_sets
                          || F->n != F->planned) ? "fill_truncated"
                  : C->yield < 0.90               ? "bad_cha_witness"
                  : C->evict_pct >= 90.0          ? "evicted"
                  : C->evict_pct <= 5.0           ? "survived"
                  :                                 "ambiguous";
    sc_fill_row(T, arm, cand_arm, F, fill_k, own_k, ms, C, v);
    plat_report_say(g_rep, "     %-20s own_k=%-3d fill=%-6zu evict=%5.1f%% "
                    "hit=%.4f dir=%.4f yield=%.3f  %.0f ms/trial  %s\n",
                    arm, own_k, F ? F->n : 0, C->evict_pct, C->hit, C->dir,
                    C->yield, ms, v);
}

/* B3, the allocation-side cross-check (spec section 4 B3). It probes the
 * CANDIDATES, not the victim: `alive_rate` near 1 says this CHA really was
 * holding fill_k x n_sets entries at one instant, which is the number
 * sf_hitme_shared_structure.md's area argument needs. Each group is rebuilt
 * from scratch because a probe DEALLOCATES the entry it proves. */
static void sc_phase_b3(sc_tgt_t *T, const sc_fill_list_t *F, int fill_k,
                        int reps, int groups, int nsample,
                        const char *arm_tag, double *alive_out)
{
    if (!F || !F->n || groups < 1) return;
    int per = nsample / groups;
    if (per < 1) per = 1;
    double best = -1.0, sum = 0.0;
    int nrow = 0;
    plat_report_say(g_rep, "\n     B3: candidate self-oracle -- %d groups x %d "
                    "samples over the build order, %d reps, one rebuild each\n",
                    groups, per, reps);
    for (int r = 0; r < reps; r++) {
        for (int g = 0; g < groups; g++) {
            /* +g so two groups never START on the same set: the fill is
             * set-major rotated, so a position that is a multiple of n_sets
             * lands on the same set for every group, and the first smoke
             * duly reported sample_set=1 for all three (smoke3). The `per`
             * samples inside a group are consecutive positions, which are
             * consecutive SETS, so within a group the spread was always
             * there -- this only removes the coincidence between them. */
            size_t pos0 = (size_t)((double)g / groups * (double)F->n)
                        + (size_t)g;
            if (pos0 + (size_t)per > F->n) pos0 = F->n - (size_t)per;

            sx_reset_lines(sc.base,
                           sc.trial_reset ? sc.trial_reset : sc.reset,
                           sc.trial_reset ? sc.n_trial : sc.nreset);
            /* the SAME victim construction sx_trial() uses -- B3 called the
             * v1 warm unconditionally, which under --sc-construct
             * alloc_m_rem also dragged in its evict_hard() on the requester
             * package */
            if (g_rm_ctx.on) rm_vict_run(sc.base, T->vlist, sc.V);
            else             hm_vict_list_warm(T->vlist, sc.V);
            g_sc_ctx.pre_base  = sc.base;
            g_sc_ctx.pre_ids   = T->bucket + sc.V;
            g_sc_ctx.pre_k     = (size_t)(fill_k - 1);
            g_sc_ctx.pre_chunk = g_sx_chunk;
            sx_wit_t W;
            sx_build_witnessed(sc.base, F->ids, F->n,
                               g_sc_alloc, (unsigned)r,
                               sc.gate_slot, g_sx_gate,
                               sc_fill_chunk_for(F, fill_k), &W);
            g_sc_ctx.pre_k = 0; g_sc_ctx.pre_ids = NULL;
            g_sc_ctx.pre_base = NULL;

            int n_hit = 0;
            double hsum = 0.0;
            for (int i = 0; i < per; i++) {
                size_t id = F->ids[pos0 + (size_t)i];
                char *p = sc.base + id * LINE_SIZE;
                smoke_pass_t P;
                static double pc[PLAT_CHA_MAX * NUM_SLOTS];
                memset(&P, 0, sizeof P); memset(pc, 0, sizeof pc);
                uint64_t tk[1];
                hm_vict_list_probe(&p, 1, tk, &P, pc);
                double hit = pc[g_sx_probe_cha * NUM_SLOTS + 1];
                hsum += hit;
                n_hit += (hit >= SC_ALIVE_CUT);
            }
            double alive = (double)n_hit / (double)per;
            sum += alive; nrow++;
            if (alive > best) best = alive;
            if (sc.orc) {
                uint32_t sset = plat_addr_set_of(sc.M,
                                    sc.pa0 + F->ids[pos0] * LINE_SIZE);
                fprintf(sc.orc, "%d,%s,%d,%d,%d,%zu,%u,%d,%d,%.4f,"
                        "%.4f,%s\n", T->id, arm_tag, fill_k, r, g, pos0, sset,
                        per,
                        n_hit, alive, hsum / per,
                        alive >= 0.90 ? "alive" : "fill_noalloc");
                fflush(sc.orc);
            }
        }
    }
    double mean = nrow ? sum / nrow : 0.0;
    if (alive_out) *alive_out = mean;
    plat_report_say(g_rep, "     B3: alive_rate mean=%.3f best-group=%.3f "
                    "over %d rows  (>= 0.90 = this CHA held %zu entries at "
                    "once)\n", mean, best, nrow,
                    (size_t)F->n + (size_t)(fill_k - 1));
}

/* B3 reps per S' rung. Lower than the formal reps on purpose: each rep is a
 * full rebuild of the rung's fill, and the quantity read is a rate over
 * groups x samples, not a per-trial verdict. */
#define SC_LADDER_B3_REPS 5

/* The S' ladder: fill only the sets that agree with the victim's above bit j,
 * i.e. a group of 2^j sets around it. It is B2's dry run, and it is also the
 * BUILD-DURATION ladder spec section 10 asks for.
 *
 * IT RUNS BOTH OWN_K ARMS AT EVERY RUNG, which the spec's version does not.
 * The spec anticipated the `lo` arm decaying with S' (the victim slowly
 * stops surviving) and told the reader to suspect the clock in that case.
 * The first smoke measured the OPPOSITE and larger effect
 * (log/hitme_setcount/smoke3): own_k = fill_k + 2 alone evicts 44% of the
 * time, and the SAME own_k with the full 2047-set fill behind it evicts 7% --
 * the fill RESCUES the victim. Only the `hi` arm can see that, so it is on
 * the ladder too: if its eviction falls off monotonically as S' (and with it
 * the build duration) grows, the mechanism is the build's length or its
 * pressure on the candidates, not aliasing. */
static void sc_phase_b_ladder(sc_tgt_t *T, const uint64_t *lad, int nlad,
                              int fill_k, int cliff)
{
    plat_report_say(g_rep, "\n     S' ladder (fill_all_lo on a group of S' "
                    "sets; the victim must survive every rung)\n");
    for (int i = 0; i < nlad; i++) {
        uint64_t sp = lad[i];
        if (sp < 1 || sp > sc.nsets || (sp & (sp - 1))) {
            plat_report_say(g_rep, "       S'=%llu is not a power of two in "
                            "1..%u -- skipped\n", (unsigned long long)sp,
                            sc.nsets);
            continue;
        }
        int j = 0;
        while ((1u << j) < sp) j++;
        uint32_t mask = (sc.nsets - 1u) & ~((1u << j) - 1u);
        uint32_t val  = T->set & mask;
        sc_fill_list_t F;
        if (sc_fill_make(&F, T, fill_k, mask, val) != 0) return;
        sx_cell_t C;
        char arm[40];
        snprintf(arm, sizeof arm, "sprime_lo_%llu", (unsigned long long)sp);
        sc_fill_arm(T, arm, &F, fill_k, cliff - 1,
                    g_sc_alloc, g_sc_alloc_nm, sc.sreps, &C);
        snprintf(arm, sizeof arm, "sprime_hi_%llu", (unsigned long long)sp);
        sc_fill_arm(T, arm, &F, fill_k, cliff + 2,
                    g_sc_alloc, g_sc_alloc_nm, sc.sreps, &C);
        /* THE number this ladder now exists for. The victim-side arms above
         * say whether the victim survives S' filled classes; they cannot say
         * whether those classes were ever filled. B3 does, per rung, and the
         * pair answers the question phase B stalled on: is the ~11 live
         * entries per class a SHARED budget across classes (live x S' roughly
         * constant, and that product is the per-CHA capacity the area
         * argument wants) or a property of the fill itself (live flat in S',
         * so the fill is what has to be fixed)? */
        snprintf(arm, sizeof arm, "sprime_b3_%llu", (unsigned long long)sp);
        double alive = -1.0;
        sc_phase_b3(T, &F, fill_k, SC_LADDER_B3_REPS, g_sc_groups,
                    g_sc_sample, arm, &alive);
        plat_report_say(g_rep, "       S'=%-5llu sets_filled=%-5zu "
                        "lines=%-6zu alive_rate=%.3f  live/class=%.1f  "
                        "live_total=%.0f\n",
                        (unsigned long long)sp, F.n / (size_t)fill_k, F.n,
                        alive, alive * fill_k,
                        alive * (double)F.n);
        sc_fill_free(&F);
    }
}

/* B2: find WHICH other class shares the victim's physical set. Only reached
 * when `fill_other_only` evicted. Each layer fills one half of the still-open
 * sets; the half that evicts holds the alias. After nbits layers the search
 * names a single set, which is then confirmed on its own with a plain
 * maskscan-style single-mask arm. */
static int sc_phase_b2(sc_tgt_t *T, int fill_k, uint32_t *alias_out)
{
    hsc_bisect_t B;
    hsc_bisect_init(&B);
    plat_report_say(g_rep, "\n     B2: fill_other_only EVICTED -- bisecting "
                    "the %u other sets for the alias class\n", sc.nsets - 1);
    int guard = 0;
    while (!hsc_bisect_done(&B, sc.nbits) && guard++ < 64) {
        int bit; uint32_t m, vs, vd;
        if (!hsc_bisect_next(&B, T->set, sc.nbits, &bit, &m, &vs, &vd)) break;
        sx_cell_t Cs, Cd;
        double es = -1.0, ed = -1.0;
        sc_fill_list_t F;
        char arm[40];

        /* the half that still contains the victim's own set: it is the one
         * whose fill EXCLUDES that set, so both halves are the same shape */
        if (sc_fill_make(&F, T, fill_k, m, vs) != 0) return -1;
        snprintf(arm, sizeof arm, "b2_bit%d_same", bit);
        if (F.n_sets > 0) {
            sc_fill_arm(T, arm, &F, fill_k, 0, g_sc_alloc,
                        g_sc_alloc_nm, sc.sreps, &Cs);
            es = Cs.evict_pct;
        }
        sc_fill_free(&F);

        if (sc_fill_make(&F, T, fill_k, m, vd) != 0) return -1;
        snprintf(arm, sizeof arm, "b2_bit%d_diff", bit);
        if (F.n_sets > 0) {
            sc_fill_arm(T, arm, &F, fill_k, 0, g_sc_alloc,
                        g_sc_alloc_nm, sc.sreps, &Cd);
            ed = Cd.evict_pct;
        }
        sc_fill_free(&F);

        if (es < 0.0 && ed < 0.0) break;
        /* Both halves evicting means more than one alias class; the search
         * can only follow one, so it follows the louder half and SAYS so --
         * a silent choice here would report one alias where there are two. */
        if (es >= 50.0 && ed >= 50.0)
            plat_report_say(g_rep, "       bit %d: BOTH halves evict "
                            "(%.1f%% / %.1f%%) -- more than one alias class; "
                            "following the louder half\n", bit, es, ed);
        else if (es < 50.0 && ed < 50.0) {
            plat_report_say(g_rep, "       bit %d: NEITHER half evicts "
                            "(%.1f%% / %.1f%%) -- the alias does not survive "
                            "the split; B2 stops here\n", bit, es, ed);
            return -1;
        }
        hsc_bisect_take(&B, m, es >= ed ? vs : vd);
        plat_report_say(g_rep, "       bit %d: same=%.1f%% diff=%.1f%% -> "
                        "mask=0x%03x val=0x%03x\n", bit, es, ed, B.mask, B.val);
    }
    if (!hsc_bisect_done(&B, sc.nbits)) return -1;
    if (alias_out) *alias_out = B.val;

    /* the confirmation: that ONE set, alone, at the same fill depth */
    size_t *g = malloc((size_t)(fill_k + 8) * sizeof *g);
    if (!g) { sc.oom = 1; return -1; }
    size_t n = hsc_enum_bit(sc.M, sc.pa0, sc.nline, T->cha, B.val, -1, 0,
                            (size_t)-1, g, (size_t)fill_k + 8);
    sc_reset_add(g, n);
    sx_cell_t C;
    memset(&C, 0, sizeof C);
    if (n >= (size_t)fill_k) {
        char arm[40];
        snprintf(arm, sizeof arm, "b2_confirm_set%u", B.val);
        sc_cell("B2", -1, arm, T->id, g, (size_t)fill_k, T->vlist,
                g_sc_alloc, sc.reps, g_sx_chunk, &C);
        sc_fill_row(T, arm, g_sc_alloc_nm, NULL, fill_k, 0, 0.0, &C,
                    C.evict_pct >= 50.0 ? "alias_confirmed" : "alias_not_confirmed");
        plat_report_say(g_rep, "     B2: alias candidate set %u, single-set "
                        "confirmation at K=%d reads %.1f%% -> %s\n", B.val,
                        fill_k, C.evict_pct,
                        C.evict_pct >= 50.0 ? "CONFIRMED" : "NOT confirmed");
    }
    free(g);
    return C.evict_pct >= 50.0 ? 0 : -1;
}

/* ---- phase C: PA[30+], across windows (spec section 4 phase C) -----------
 *
 * A 1 GiB hugepage pins PA[63:30], so NOTHING inside one window can say
 * whether those bits are in the index. Phase C opens more windows (C1) or a
 * pool of 2 MiB pages (C2) and asks the same flip question across them.
 *
 * The mask is the kernel's, not ours: each window pair tests ONE multi-bit
 * `hi_xor_mask`, and a flat arm can only say "at least one bit in this mask
 * is in the index". C2's masks are random and many, which gives a dilution
 * factor rather than a bit list. Both are in the spec's blind spots. */
typedef struct {
    plat_buf_t      buf;
    int             have;
    char           *base;
    uint64_t        pa0;
    plat_addr_map_t M;
    int             rand_ok, rand_tested;
    size_t         *bucket;
    size_t          nb;
} sc_win_t;

/* Calibrate a new window: its base_cha is MEASURED (it is a property of
 * PA[63:30] and cannot be carried over), its delta table is COPIED from the
 * reference window and then re-verified by random XOR compositions. 100% or
 * the window is not usable -- a wrong map here moves candidates to another
 * slice, and the witness would only notice once there were many of them. */
static int sc_window_map(plat_addr_map_t *W, char *base, uint64_t pa0,
                         const plat_addr_map_t *ref, int nrand,
                         int *ok_out, int *tested_out)
{
    plat_addr_map_init(W);
    W->base_pa = pa0; W->sock = g_home_pkg; W->node = g_node;
    W->set_lo = ref->set_lo; W->set_hi = ref->set_hi;
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        W->delta[b] = ref->delta[b];

    plat_cha_program(g_cha, SX_WIT_SLOTS, NUM_SLOTS);
    plat_cpu_pin(g_home_cpu);
    (void)plat_cpu_ramp();
    int bc = sx_measure_cha((volatile uint64_t *)base, g_sx_scan_reps, g_sx_k);
    if (bc < 0) return -1;
    W->base_cha = bc;

    uint64_t rs = g_sc_seed ^ pa0;
    int ok = 0, tested = 0, seen[PLAT_CHA_MAX];
    memset(seen, 0, sizeof seen);
    seen[bc] = 1;
    for (int i = 0; i < nrand; i++) {
        rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
        uint64_t off = rs & PLAT_ADDR_WIN_MASK;
        int c = sx_measure_cha((volatile uint64_t *)(base + off),
                               g_sx_scan_reps, g_sx_k);
        if (c < 0) continue;
        int pred = plat_addr_cha_of(W, pa0 + off);
        if (pred < 0) continue;
        tested++; ok += (c == pred);
        seen[c] = 1;
    }
    W->lin_tested = tested; W->lin_ok = ok;
    W->linear = (tested > 0 && ok == tested);
    W->nslice = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) W->nslice += seen[i] != 0;
    if (ok_out) *ok_out = ok;
    if (tested_out) *tested_out = tested;
    return 0;
}

static void sc_xwin_row(const char *tag, const sc_tgt_t *T, const char *vwin,
                        const char *cwin, uint64_t vpa, uint64_t cpa,
                        uint64_t xmask, int vcha, int ccha, const char *kind,
                        const char *arm, size_t K, const sx_cell_t *C,
                        const char *verdict)
{
    if (!sc.xwin) return;
    fprintf(sc.xwin, "%s,%d,%s,%s,0x%llx,0x%llx,0x%llx,%d,%d,%s,%s,%zu,%d,"
            "%.1f,%d,%.4f,%.4f,%.4f,%.4f,%s\n",
            tag, T->id, vwin, cwin, (unsigned long long)vpa,
            (unsigned long long)cpa, (unsigned long long)xmask, vcha, ccha,
            kind, arm, K, C->reps, C->evict_pct, C->build_pct >= 50.0,
            C->yield, C->lookup, C->hit, C->dir, verdict);
    fflush(sc.xwin);
    plat_report_csv_row(g_rep, "%s,-1,%s,%zu,%d,%.1f,%d,%.4f,%.4f,%.4f,%s",
                        tag, arm, K, C->reps, C->evict_pct,
                        C->build_pct >= 50.0, C->hit, C->dir, C->lookup,
                        verdict);
}

/* physical address of byte @off in a (possibly multi-chunk) buffer */
static uint64_t sc_phys_at(const plat_buf_t *b, size_t off)
{
    size_t acc = 0;
    for (size_t i = 0; i < b->nchunks; i++) {
        if (off < acc + b->chunks[i].bytes)
            return b->chunks[i].phys + (off - acc);
        acc += b->chunks[i].bytes;
    }
    return 0;
}

/* C1: N extra 1 GiB windows. Returns h_C (window pairs whose flip arm went
 * flat with a working self arm), and sets *bad when any window's map gate or
 * self arm failed. */
static int sc_phase_c1(sc_tgt_t *T, int nwin, int *bad, int *unresolved,
                       uint64_t *first_mask)
{
    int h_c = 0;
    sc_win_t *W = calloc((size_t)nwin, sizeof *W);
    if (!W) { sc.oom = 1; return 0; }
    plat_report_say(g_rep, "\n   phase C1: %d extra 1 GiB window(s) beside the "
                    "victim's\n", nwin);

    for (int i = 0; i < nwin; i++) {
        if (plat_buf_alloc(&W[i].buf, SX_GIB, g_node, PLAT_PAGE_1G) != 0
            || W[i].buf.nchunks != 1) {
            /* spec section 9.4: a 2 MiB fallback is a DIFFERENT mode, never a
             * silent substitute */
            fprintf(stderr, "phase C1: no %d-th free 1 GiB hugepage on node "
                    "%d. Reserve more (echo N > /sys/devices/system/node/"
                    "node%d/hugepages/hugepages-1048576kB/nr_hugepages) or "
                    "run C2 explicitly with --sc-2m-pool; this code will NOT "
                    "fall back to 2 MiB (spec section 9.4)\n",
                    i + 2, g_node, g_node);
            if (W[i].buf.base) plat_buf_free(&W[i].buf);
            *bad = 1;
            break;
        }
        W[i].have = 1;
        W[i].base = (char *)W[i].buf.chunks[0].virt;
        W[i].pa0  = W[i].buf.chunks[0].phys;
        plat_cpu_pin(g_home_cpu);
        for (size_t o = 0; o < SX_GIB; o += LINE_SIZE)
            _mm_clflush(W[i].base + o);
        _mm_mfence();

        if (sc_window_map(&W[i].M, W[i].base, W[i].pa0, sc.M, g_sx_rand,
                          &W[i].rand_ok, &W[i].rand_tested) != 0) {
            plat_report_say(g_rep, "     window %d pa=0x%012llx: base_cha "
                            "probe did not resolve -- bad_window_map\n",
                            i + 1, (unsigned long long)W[i].pa0);
            *bad = 1;
            continue;
        }
        uint64_t xmask = (sc.pa0 ^ W[i].pa0) & ~(SX_GIB - 1);
        plat_report_say(g_rep, "     window %d pa=0x%012llx base_cha=%d "
                        "hi_xor_mask=0x%llx  XOR check %d/%d\n", i + 1,
                        (unsigned long long)W[i].pa0, W[i].M.base_cha,
                        (unsigned long long)xmask, W[i].rand_ok,
                        W[i].rand_tested);
        if (!W[i].M.linear) {
            plat_report_say(g_rep, "       [FAIL] window_map_gate\n");
            *bad = 1;
            continue;
        }

        size_t cap = (size_t)SX_MAX_BUCKET;
        W[i].bucket = malloc(cap * sizeof *W[i].bucket);
        if (!W[i].bucket) { sc.oom = 1; break; }
        W[i].nb = hsc_enum_bit(&W[i].M, W[i].pa0, sc.nline, T->cha, T->set,
                               -1, 0, (size_t)-1, W[i].bucket, cap);
        if (W[i].nb < (size_t)sc.V + (size_t)g_sc_k + 8) {
            plat_report_say(g_rep, "       bucket holds %zu lines -- too thin, "
                            "window skipped\n", W[i].nb);
            *bad = 1;
            continue;
        }

        /* both arms reset BOTH windows */
        g_sc_ctx.nreset = 2;
        g_sc_ctx.reset[0].base = sc.base;
        g_sc_ctx.reset[0].ids  = sc.reset;
        g_sc_ctx.reset[0].n    = sc.nreset;
        g_sc_ctx.reset[1].base = W[i].base;
        g_sc_ctx.reset[1].ids  = W[i].bucket;
        g_sc_ctx.reset[1].n    = W[i].nb;
        g_sc_ctx.cand_base     = W[i].base;

        char wname[24];
        snprintf(wname, sizeof wname, "w%d", i + 1);

        /* xwin_self FIRST: it is what makes a flat xwin_flip readable. Its
         * victim lives in the candidate window, so vlist points there. */
        char *sv[SX_MAX_VICT];
        for (unsigned v = 0; v < sc.V; v++)
            sv[v] = W[i].base + W[i].bucket[v] * LINE_SIZE;
        sx_cell_t S, F;
        sc_cell("C1", -1, "xwin_self", T->id, W[i].bucket + sc.V,
                (size_t)g_sc_k, sv, g_sc_alloc, sc.reps,
                g_sx_chunk, &S);
        sc_xwin_row("C1", T, wname, wname, W[i].pa0, W[i].pa0, 0,
                    W[i].M.base_cha, W[i].M.base_cha, "1g", "xwin_self",
                    (size_t)g_sc_k, &S,
                    S.evict_pct >= HSC_SELF_CUT ? "self_ok" : "flip_build_broken");

        sc_cell("C1", -1, "xwin_flip", T->id, W[i].bucket + sc.V,
                (size_t)g_sc_k, T->vlist, g_sc_alloc, sc.reps,
                g_sx_chunk, &F);
        hsc_bit_verdict_t v = hsc_bit_verdict(F.evict_pct, S.evict_pct);
        sc_xwin_row("C1", T, "w0", wname, sc.pa0, W[i].pa0, xmask,
                    sc.M->base_cha, W[i].M.base_cha, "1g", "xwin_flip",
                    (size_t)g_sc_k, &F, hsc_bit_verdict_name(v));
        plat_report_say(g_rep, "       xwin_self=%.1f%%  xwin_flip=%.1f%%  -> "
                        "%s\n", S.evict_pct, F.evict_pct,
                        hsc_bit_verdict_name(v));
        if (v == HSC_BIT_FLIP_BUILD_BROKEN) *bad = 1;
        else if (v == HSC_BIT_INDEX) {
            h_c++;
            (*unresolved)++;      /* a multi-bit mask: at least one bit, but
                                   * which one needs more windows */
            if (first_mask && !*first_mask) *first_mask = xmask;
        }
        g_sc_ctx.nreset = 0; g_sc_ctx.cand_base = NULL;
    }

    for (int i = 0; i < nwin; i++) {
        free(W[i].bucket);
        if (W[i].have) plat_buf_free(&W[i].buf);
    }
    free(W);
    /* h_C counts BITS, and one flat window pair proves only that its mask
     * holds at least one. Reporting it as one bit is the honest floor; the
     * unresolved counter is what stops the class count being quoted. */
    return h_c ? 1 : 0;
}

/* C2: a pool of 2 MiB pages. One page contributes EXACTLY ONE candidate for
 * (target_cha, target_set) -- inside a 2 MiB page PA[20:17] runs over all 16
 * values at a fixed PA[16:6], and the hash is full rank on those four bits.
 * The pages' PA[63:21] is whatever the kernel handed out, which is exactly a
 * random multi-bit mask over PA[30+]. */
static int sc_phase_c2(sc_tgt_t *T, int npage, const uint64_t *lad, int nlad,
                       int *bad)
{
    plat_buf_t pool;
    if (plat_buf_alloc(&pool, (size_t)npage * (2ULL << 20), g_node,
                       PLAT_PAGE_2M) != 0) {
        fprintf(stderr, "phase C2: cannot get %d x 2 MiB on node %d\n",
                npage, g_node);
        *bad = 1;
        return 0;
    }
    char *pbase = (char *)pool.base;
    size_t npg = pool.bytes / (2ULL << 20);
    plat_cpu_pin(g_home_cpu);
    for (size_t o = 0; o < pool.bytes; o += LINE_SIZE) _mm_clflush(pbase + o);
    _mm_mfence();

    size_t *cand = malloc(npg * sizeof *cand);
    if (!cand) { sc.oom = 1; plat_buf_free(&pool); return 0; }
    size_t ncand = 0;
    int n_bad_page = 0;
    plat_report_say(g_rep, "\n   phase C2: %zu x 2 MiB pool pages, one "
                    "base_cha probe each\n", npg);
    for (size_t p = 0; p < npg; p++) {
        size_t off = p * (2ULL << 20);
        uint64_t ppa = sc_phys_at(&pool, off);
        plat_addr_map_t PM;
        plat_addr_map_init(&PM);
        PM.base_pa = ppa; PM.sock = g_home_pkg; PM.node = g_node;
        PM.set_lo = sc.M->set_lo; PM.set_hi = sc.M->set_hi;
        for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
            PM.delta[b] = sc.M->delta[b];
        plat_cha_program(g_cha, SX_WIT_SLOTS, NUM_SLOTS);
        plat_cpu_pin(g_home_cpu);
        int bc = sx_measure_cha((volatile uint64_t *)(pbase + off),
                                g_sx_scan_reps, g_sx_k);
        if (bc < 0) { n_bad_page++; continue; }
        PM.base_cha = bc;

        int hits = 0;
        size_t pick = 0;
        for (size_t l = 0; l < (2ULL << 20) / LINE_SIZE; l++) {
            uint64_t pa = ppa + l * LINE_SIZE;
            if (plat_addr_set_of(&PM, pa) != T->set) continue;
            if (plat_addr_cha_of(&PM, pa) != T->cha) continue;
            hits++; pick = off / LINE_SIZE + l;
        }
        /* exactly one, or the page's map is wrong and its candidate would
         * land on another slice -- the witness only sees that in aggregate */
        if (hits != 1) { n_bad_page++; continue; }
        cand[ncand++] = pick;
    }
    plat_report_say(g_rep, "     %zu usable pages, %d rejected (base_cha "
                    "unresolved or != 1 congruent line)\n", ncand, n_bad_page);
    if (ncand < 8) {
        plat_report_say(g_rep, "     [FAIL] pool too small to run a ladder\n");
        *bad = 1;
        free(cand); plat_buf_free(&pool);
        return 0;
    }
    hm_rng = g_sc_seed;
    hm_shuffle(cand, ncand);

    g_sc_ctx.nreset = 2;
    g_sc_ctx.reset[0].base = sc.base;
    g_sc_ctx.reset[0].ids  = sc.reset;
    g_sc_ctx.reset[0].n    = sc.nreset;
    g_sc_ctx.reset[1].base = pbase;
    g_sc_ctx.reset[1].ids  = cand;
    g_sc_ctx.reset[1].n    = ncand;
    g_sc_ctx.cand_base     = pbase;

    int evicting = 0;
    for (int i = 0; i < nlad; i++) {
        size_t K = (size_t)lad[i];
        if (K > ncand) break;
        sx_cell_t C;
        sc_cell("C2", -1, "pool_ladder", T->id, cand, K, T->vlist,
                g_sc_alloc, sc.reps, g_sx_chunk, &C);
        sc_xwin_row("C2", T, "w0", "pool", sc.pa0, 0, 0, sc.M->base_cha, -1,
                    "2m_pool", "pool_ladder", K, &C,
                    C.evict_pct >= 90.0 ? "evicting" : "keep");
        plat_report_say(g_rep, "     K=%-4zu evict=%5.1f%% hit=%.4f dir=%.4f "
                        "yield=%.3f\n", K, C.evict_pct, C.hit, C.dir, C.yield);
        if (C.evict_pct >= 90.0 && !evicting) evicting = (int)K;
    }
    g_sc_ctx.nreset = 0; g_sc_ctx.cand_base = NULL;
    plat_report_say(g_rep, "     C2 cliff at K=%d (setxways' own integer "
                    "ladder is the comparison; a DILUTED ramp means PA[30+] "
                    "bits are in the index)\n", evicting);
    free(cand); plat_buf_free(&pool);
    return evicting;
}

/* ---- the mode ------------------------------------------------------------ */

static int sc_parse_targets(const char *sel, int *cha, uint32_t *set, int max)
{
    if (!sel || !*sel) return 0;
    int n = 0;
    const char *p = sel;
    while (*p && n < max) {
        int c; unsigned s;
        if (sscanf(p, "%d:%u", &c, &s) != 2) {
            fprintf(stderr, "--sc-targets wants cha:set pairs (got '%s')\n", p);
            return -1;
        }
        cha[n] = c; set[n] = s; n++;
        const char *q = strchr(p, ',');
        if (!q) break;
        p = q + 1;
    }
    return n;
}

static int run_hitme_setcount(void)
{
    /* ---- config -------------------------------------------------------- */
    int set_lo = 6, set_hi = 16;
    const char *set_src = "cli";
    plat_addr_map_t ref;
    int have_ref = 0;
    if (g_sx_map_in) {
        if (plat_addr_map_load(&ref, g_sx_map_in) != 0) {
            fprintf(stderr, "--map-in: cannot read %s\n", g_sx_map_in);
            return 1;
        }
        if (ref.set_lo <= 0 || ref.set_hi < ref.set_lo) {
            fprintf(stderr, "--map-in %s carries no VERIFIED set range\n",
                    g_sx_map_in);
            return 1;
        }
        set_lo = ref.set_lo; set_hi = ref.set_hi; set_src = "map_in";
        have_ref = 1;
    } else if (sscanf(g_sx_setbits, "%d:%d", &set_lo, &set_hi) != 2
               || set_lo < 6 || set_hi < set_lo || set_hi > 29) {
        fprintf(stderr, "--set-bits wants lo:hi inside 6..29 (got %s)\n",
                g_sx_setbits);
        return 1;
    }
    int hb_lo = 17, hb_hi = 29;
    if (sscanf(g_sc_hibits, "%d-%d", &hb_lo, &hb_hi) != 2
        || hb_lo <= set_hi || hb_hi > PLAT_ADDR_BIT_HI || hb_hi < hb_lo) {
        fprintf(stderr, "--sc-hibits wants lo-hi with lo > %d (the set index) "
                "and hi <= %d (a 1 GiB window); PA[30+] is phase C, not phase "
                "A (got %s)\n", set_hi, PLAT_ADDR_BIT_HI, g_sc_hibits);
        return 1;
    }
    if (hb_hi - hb_lo + 1 > SC_MAX_HIBITS) {
        fprintf(stderr, "--sc-hibits spans more than %d bits\n", SC_MAX_HIBITS);
        return 1;
    }
    uint64_t rlad[SC_MAX_LADDER], flad[SC_MAX_LADDER];
    int nrlad = hm_parse_u64_list(g_sc_randlad, rlad, SC_MAX_LADDER,
                                  "--sc-rand-ladder");
    if (nrlad <= 0) return 1;
    int nflad = 0;
    if (g_sc_fillladder) {
        nflad = hm_parse_u64_list(g_sc_fillladder, flad, SC_MAX_LADDER,
                                  "--sc-fill-ladder");
        if (nflad < 0) return 1;
    }
    int do_a = sx_has(g_sc_phases, "A"), do_b = sx_has(g_sc_phases, "B");
    int do_c = sx_has(g_sc_phases, "C"), do_d = sx_has(g_sc_phases, "D");
    if (!do_a && !do_b && !do_c && !do_d) {
        fprintf(stderr, "--sc-phases matched nothing (want A,B,C,D)\n");
        return 1;
    }
    /* spec section 9.3: fill_k is the setxways cliff. A default here would
     * bake a measured result into the binary, where nothing can audit it. */
    if ((do_b || do_d) && g_sc_fill_k < 1) {
        fprintf(stderr, "--sc-fill-k is MANDATORY for phase B: it is the "
                "per-set cliff measured by --hitme-setxways (see "
                "doc/opened_issues/hitme_setxways_reduction/README.md). It has "
                "no default on purpose (spec section 9.3)\n");
        return 1;
    }
    unsigned V = (unsigned)g_hm_victims;
    if (V < 1 || V > SX_MAX_VICT) {
        fprintf(stderr, "--victims must be 1..%d (the spec's arms want 1)\n",
                SX_MAX_VICT);
        return 1;
    }
    if (g_sc_reps < 1 || g_sc_reps > SX_MAX_REPS
        || g_sc_sreps < 1 || g_sc_sreps > SX_MAX_REPS) {
        fprintf(stderr, "--sc-reps/--sc-screen-reps must be 1..%d\n",
                SX_MAX_REPS);
        return 1;
    }
    if (g_sc_groups < 1 || g_sc_groups > SC_MAX_GROUPS) {
        fprintf(stderr, "--sc-groups must be 1..%d\n", SC_MAX_GROUPS);
        return 1;
    }
    if (g_sc_windows < 0 || g_sc_windows > SC_MAX_WIN) {
        fprintf(stderr, "--sc-windows must be 0..%d\n", SC_MAX_WIN);
        return 1;
    }
    int gate_slot = strcmp(g_sx_wit_evt, "requests_reads") == 0
                  ? SX_W_REQ : SX_W_TOR;
    if (strcmp(g_sx_wit_evt, "requests_reads") && strcmp(g_sx_wit_evt, "tor_ia")) {
        fprintf(stderr, "--build-cha-event must be tor_ia or requests_reads\n");
        return 1;
    }
    int dcha[SC_MAX_TGT]; uint32_t dset[SC_MAX_TGT];
    int nd = sc_parse_targets(g_sc_targets, dcha, dset, SC_MAX_TGT);
    if (nd < 0) return 1;
    if (do_d && nd == 0) {
        fprintf(stderr, "phase D needs --sc-targets cha:set,...\n");
        return 1;
    }

    /* ---- the shared window / map / bucket / gate setup ------------------ */
    static size_t bucket_store[SX_MAX_BUCKET];
    sx_env_t E;
    if (sx_env_open(&E, "setcount", V, set_lo, set_hi, set_src,
                    &ref, have_ref, bucket_store) != 0)
        return 1;

    /* sx_env_close() sets these to -1 once it has restored them, and the
     * manifest is written after the close -- so the as-found MSR 0x1a4 has to
     * be captured now or the run records a lie about the machine it ran on. */
    long long pf_h = E.pf_h, pf_r = E.pf_r;

    /* ---- the construction (ds v4 section 3.1) ---------------------------
     * alloc_m_rem is home store -> remote store, probed by ONE home load.
     * The home store is not a spare step: on this part an entry is allocated
     * if and only if the remote request is answered by a data FORWARD out of
     * a home-socket cache, so the home store is what gives the remote RFO
     * something to be forwarded from. Its no-allocation control is
     * local_only (the home store alone): identical home-side traffic,
     * identical home SF occupancy, no remote step -- so the difference
     * between the two arms is exactly one forward-allocation.
     *
     * Setting g_rm_ctx.on also routes the victim build through rm_vict_run(),
     * the candidate builds through the HOLDER POOL (so same-set candidates
     * spread over several far cores instead of overflowing one core's L2 set
     * dirty), and the probe to the home core with SNOOPS_SENT in slot 3. */
    int holders[RM_MAX_HOLDERS], nholder = 0, rm_on = 0;
    long long pf_hold[RM_MAX_HOLDERS];
    if (!strcmp(g_sc_construct, "alloc_m_rem")) {
        g_sc_alloc      = HM_ARMS[HM_A_ALLOC_M_REM].build;
        g_sc_alloc_nm   = HM_ARMS[HM_A_ALLOC_M_REM].name;
        g_sc_noalloc    = HM_ARMS[HM_A_LOCAL_ONLY].build;
        g_sc_noalloc_nm = HM_ARMS[HM_A_LOCAL_ONLY].name;
        nholder = rm_parse_holders(g_rm_holders, holders, RM_MAX_HOLDERS);
        if (nholder < 1) { sx_env_close(&E); return 1; }
        for (int i = 0; i < nholder; i++)
            pf_hold[i] = plat_cpu_prefetch_disable(holders[i]);
        if (rm_pool_start(holders, nholder) != 0) {
            for (int i = 0; i < nholder; i++)
                plat_cpu_prefetch_restore(holders[i], pf_hold[i]);
            sx_env_close(&E); return 1;
        }
        rm_on = 1;
        /* The witness' sync carve-out must follow the synchronisation that is
         * ACTUALLY used. v1 hands off over a ticket line whose slice
         * sx_env_open() registers in g_sx_sync_cha; the holder pool instead
         * hands off over its own mutex/condvar, and the home core touches
         * that line several times per chunk. Measured 2026-08-23 at K=32:
         * ~12 TOR_INSERTS.IA on one non-target slice against ~35 on the
         * target, which the runner-up dominance term (<= 0.25 x target + 3)
         * reads as "the build spread" and fails on ~2 reps in 3. Point the
         * carve-out at the pool's own line instead. */
        /* The v1 witness carve-out does not transfer. v1 hands off over a
         * spin ticket line whose slice sx_env_open() registers; the holder
         * pool hands off by BLOCKING on a mutex/condvar, and that path's
         * kernel work lands as TOR_INSERTS.IA spread over EVERY slice of the
         * home package. Measured 2026-08-23 with the memory ops switched off
         * (64 dry builds, K=32, chunk 8): ~4200 inserts on the loudest slice
         * against ~3990 on the runner-up -- broad, not one line, so there is
         * nothing to carve out. It does not cancel in WORK-IDLE either,
         * because only the WORK pass makes the main thread actually block.
         * Hence the cell-level witness rule below (sc_wit_cell_ok): per-line
         * yield on the target, plus 2x dominance over the loudest other
         * slice, both taken on the cell's MEDIANS. The per-rep share/
         * dominance test stays in the CSV as a diagnostic. */
        memset(&g_rm_ctx, 0, sizeof g_rm_ctx);
        g_rm_ctx.on          = 1;
        g_rm_ctx.probe_cpu   = g_home_cpu;
        g_rm_ctx.nholder     = nholder;
        for (int i = 0; i < nholder; i++) g_rm_ctx.holder[i] = holders[i];
        g_rm_ctx.vict_build      = RM_ARMS[RM_A_WARM].build;
        g_rm_ctx.vict_has_holder = 1;
        g_rm_ctx.probe_slots     = RM_PROBE_SLOTS;
    } else if (!strcmp(g_sc_construct, "alloc_fwd")) {
        g_sc_alloc      = HM_ARMS[HM_A_ALLOC].build;
        g_sc_alloc_nm   = HM_ARMS[HM_A_ALLOC].name;
        g_sc_noalloc    = HM_ARMS[HM_A_NOALLOC].build;
        g_sc_noalloc_nm = HM_ARMS[HM_A_NOALLOC].name;
    } else {
        fprintf(stderr, "--sc-construct must be alloc_m_rem or alloc_fwd "
                "(got %s)\n", g_sc_construct);
        sx_env_close(&E); return 1;
    }
    plat_report_say(g_rep, "   construction=%s (victim %s, candidates %s, "
                    "no-alloc control %s, probe = %s core)\n",
                    g_sc_construct,
                    rm_on ? "home store -> remote store" : "v1 warm_e_fwd",
                    g_sc_alloc_nm, g_sc_noalloc_nm,
                    rm_on ? "HOME" : "remote");
    if (rm_on) {
        char b[128]; int o = 0;
        for (int i = 0; i < nholder && o < (int)sizeof b - 8; i++)
            o += snprintf(b + o, sizeof b - (size_t)o, "%s%d",
                          i ? "," : "", holders[i]);
        plat_report_say(g_rep, "   victim holder cpu=%d  candidate holders: "
                        "%s\n", g_req_cpu, b);
    }

    memset(&sc, 0, sizeof sc);
    memset(&g_sc_ctx, 0, sizeof g_sc_ctx);
    sc.base = E.base; sc.pa0 = E.pa0; sc.nline = E.nline; sc.M = &E.M;
    sc.nbits = set_hi - set_lo + 1;
    sc.nsets = plat_addr_nsets(&E.M);
    sc.gate_slot = gate_slot; sc.V = V;
    sc.reps = g_sc_reps; sc.sreps = g_sc_sreps;
    sc.seen = calloc((sc.nline + 7) / 8, 1);
    if (!sc.seen) { sx_env_close(&E); return 1; }

    /* The two-core ticket line. As in the maskscan it cannot dodge every
     * group's SET -- phase B fills all 2048 of them -- so it dodges the
     * SLICE, which is what both the witness carve-out and the conflict
     * relation key on. */
    size_t sync_id = 0;
    for (size_t id = 1; id < E.nline; id++) {
        int c = plat_addr_cha_of(&E.M, E.pa0 + id * LINE_SIZE);
        if (c < 0 || c == E.tcha) continue;
        sync_id = id; break;
    }
    if (!sync_id) {
        fprintf(stderr, "no line available for the sync ticket\n");
        free(sc.seen); sx_env_close(&E); return 1;
    }
    g_sx_sync_cha  = plat_addr_cha_of(&E.M, E.pa0 + sync_id * LINE_SIZE);
    g_sx_job.tickp = (volatile long *)(E.base + sync_id * LINE_SIZE);
    *g_sx_job.tickp = 0;
    plat_report_say(g_rep, "   two-core ticket line: id=%zu cha=%d (a "
                    "different SLICE from every group)\n", sync_id,
                    g_sx_sync_cha);

    /* ---- CSVs ---------------------------------------------------------- */
    sc.hib  = smoke_csv_open("hitme_setcount_hibits.csv");
    sc.fill = smoke_csv_open("hitme_setcount_fill.csv");
    sc.orc  = smoke_csv_open("hitme_setcount_fill_oracle.csv");
    sc.xwin = smoke_csv_open("hitme_setcount_xwin.csv");
    sc.bcha = smoke_csv_open("hitme_setcount_build_cha.csv");
    g_sx_csv_reps = smoke_csv_open("hitme_setcount_reps.csv");
    if (sc.hib) fprintf(sc.hib,
        "phase,target_id,basepoint_set,bit,fold_bit,arm,K,reps,evict_pct,"
        "empty_pct,build_cha_pass,target_cha_delta,runner_delta,yield,"
        "victim_lookup_med_per_op,victim_hit_med_per_op,"
        "victim_dir_med_per_op,victim_lat_med_ns,verdict\n");
    if (sc.fill) fprintf(sc.fill,
        "phase,target_id,arm,cand_arm,n_sets_filled,set_group_mask,"
        "set_group_val,fill_k,own_k,n_lines_planned,n_lines_built,fill_chunk,"
        "own_chunk,build_ms,reps,evict_pct,build_cha_pass,target_cha_delta,"
        "yield,victim_lookup_med_per_op,victim_hit_med_per_op,"
        "victim_dir_med_per_op,verdict\n");
    if (sc.orc) fprintf(sc.orc,
        "target_id,arm,fill_k,rep,group,sample_pos,sample_set,n_sampled,"
        "n_hit,alive_rate,hitme_hit_med,verdict\n");
    if (sc.xwin) fprintf(sc.xwin,
        "phase,target_id,victim_window,cand_window,victim_base_pa,"
        "cand_base_pa,hi_xor_mask,victim_base_cha,cand_base_cha,window_kind,"
        "arm,K,reps,evict_pct,build_cha_pass,yield,"
        "victim_lookup_med_per_op,victim_hit_med_per_op,"
        "victim_dir_med_per_op,verdict\n");
    if (sc.bcha) fprintf(sc.bcha,
        "target_id,phase,arm,bit,K,rep,cha,event_name,delta\n");
    if (g_sx_csv_reps) fprintf(g_sx_csv_reps,
        "phase,bit,target_id,arm,K,rep,lookup,hit,dir,lat_ns,evicted,"
        "entry_dead,build_pass,target_cha_delta,runner_delta,yield,share,"
        "lookup_pkg,hit_pkg\n");
    plat_report_csv_header(g_rep,
        "phase,bit,arm,K,reps,evict_pct,build_cha_pass,hit_med,dir_med,"
        "lookup_med,verdict");

    const step_t *ALLOC   = g_sc_alloc;
    const step_t *NOALLOC = g_sc_noalloc;
    uint64_t ticks[SX_MAX_VICT];
    sc.ticks = ticks;

    /* ---- results ------------------------------------------------------- */
    int h_a = 0, h_c = 0, folds = 0, amb = 0, broken = 0, split_bad = 0;
    int bp2_amb = 0, bp2_broken = 0, bp2_split_bad = 0, bp2_h_a = 0;
    int n_bits = 0, n_bp2 = 0;
    sc_bit_t bits[SC_MAX_HIBITS], bp2bits[SC_MAX_HIBITS];
    int gates_ok = 1, anchor_ok = 1, witness_ok = 1;
    int fill_ok = -1;              /* -1 = phase B not run                  */
    int alias_found = 0, shared_pool = 0, truncated = 0, noalloc_bad = 0;
    int generic_pressure = 0, window_bad = 0, c_unresolved = 0;
    uint32_t alias_set = 0;
    double alive_rate = -1.0, ev_other = -1.0, ev_lo = -1.0, ev_hi = -1.0;
    /* ev_other / ev_lo / ev_noal take the WORST group (the victim must
     * survive all of them); ev_hi takes the WEAKEST positive control. */
    double ev_own = -1.0, ev_noal = -1.0;
    uint64_t c1_mask = 0;
    int c2_cliff = 0;

    sc_tgt_t T0;
    if (sc_tgt_open(&T0, 0, E.tcha, E.tset, E.bucket, SX_MAX_BUCKET,
                    E.nb - E.n_form) != 0) {
        fprintf(stderr, "target bucket too small\n");
        goto done;
    }
    plat_report_say(g_rep, "\n   target 0: cha=%d set=%u bucket=%zu formal=%zu "
                    "fill_k=%d phases=%s\n", T0.cha, T0.set, T0.nb, T0.n_form,
                    g_sc_fill_k, g_sc_phases);

    /* ================= phase A ========================================== */
    if (do_a) {
        sc_gates_t G;
        sc_gates("A", &T0, ALLOC, &G);
        gates_ok &= G.n0_gate;
        anchor_ok &= (G.anchor.evict_pct >= HSC_SELF_CUT);
        witness_ok &= rm_on
                    ? sc_wit_cell_ok(G.anchor.yield, G.anchor.tgt_med,
                                     G.anchor.run_med)
                    : (G.anchor.build_pct >= 50.0);

        size_t scap = T0.nb + 8;
        size_t *scr = malloc(scap * sizeof *scr);
        if (scr) { sc_phase_a0(&T0, rlad, nrlad, scr, scap, NULL); free(scr); }
        else sc.oom = 1;
        h_a = sc_phase_a("A", &T0, hb_lo, hb_hi, sc.reps, 1, set_lo,
                         bits, &n_bits, &amb, &broken, &split_bad);
        for (int i = 0; i < n_bits; i++) if (bits[i].v == HSC_BIT_FOLDED) folds++;

        /* the second basepoint: the same single-bit arms at another set. A
         * bit that reads differently there is not a property of the index. */
        uint32_t bp2 = (T0.set ^ (uint32_t)MS_BP2_DEFAULT) & (sc.nsets - 1u);
        static size_t bp2_store[SX_MAX_BUCKET];
        sc_tgt_t T2;
        if (sc_tgt_open(&T2, 0, T0.cha, bp2, bp2_store, SX_MAX_BUCKET, 0) == 0) {
            plat_report_say(g_rep, "\n     second basepoint: set=%u\n", bp2);
            sc_gates_t G2;
            sc_gates("Abp2", &T2, ALLOC, &G2);
            if (G2.n0_gate && G2.anchor.evict_pct >= HSC_SELF_CUT)
                bp2_h_a = sc_phase_a("Abp2", &T2, hb_lo, hb_hi, sc.sreps, 0,
                                     set_lo, bp2bits, &n_bp2, &bp2_amb,
                                     &bp2_broken, &bp2_split_bad);
            else
                plat_report_say(g_rep, "     basepoint2 gates did not "
                                "reproduce -- its rows are recorded but do "
                                "NOT bind\n");
        } else {
            plat_report_say(g_rep, "     basepoint2 bucket too thin -- "
                            "skipped\n");
        }
    }

    /* ================= phase B ========================================== */
    if (do_b) {
        sc_gates_t G;
        sc_gates("B", &T0, ALLOC, &G);
        gates_ok &= G.n0_gate;
        anchor_ok &= (G.anchor.evict_pct >= HSC_SELF_CUT);
        witness_ok &= rm_on
                    ? sc_wit_cell_ok(G.anchor.yield, G.anchor.tgt_med,
                                     G.anchor.run_med)
                    : (G.anchor.build_pct >= 50.0);

        /* The set groups this run sweeps. --sc-fill-groups 1 is the spec's
         * one-shot fill of all 2047 other sets; N > 1 splits them by the low
         * N-1 bits of the set index into disjoint groups that are swept one
         * after another. Every mask is still covered -- a victim aliasing
         * with ANY single other set meets that set inside its own group --
         * but the structure never has to hold N times more entries than it
         * can. The first run needed this: at fill_k = 24 the one-shot fill
         * asks for 49128 entries on one slice, B3's alive_rate read 0.78,
         * and the own-set pressure arm stopped evicting entirely once the
         * fill passed ~24k lines (log/hitme_setcount/smoke4's S' ladder). */
        int cliff = g_sc_cliff > 0 ? g_sc_cliff : g_sc_fill_k;
        int scoped = (strcmp(g_sc_rscope, "arm") == 0);
        if (!scoped && strcmp(g_sc_rscope, "trial")) {
            fprintf(stderr, "--sc-reset-scope must be arm or trial\n");
            goto done;
        }
        int ng_fill = g_sc_fill_groups < 1 ? 1 : g_sc_fill_groups;
        if (ng_fill & (ng_fill - 1)) {
            fprintf(stderr, "--sc-fill-groups must be a power of two\n");
            ng_fill = 1;
        }
        uint32_t gmask = (uint32_t)(ng_fill - 1);

        /* Register EVERY group's lines for reset BEFORE the first group runs.
         * The leftover discipline needs all of them in the reset set anyway
         * (spec section 9.1), and registering them lazily made the reset set
         * -- and therefore each trial's cost and each trial's preamble --
         * grow group by group. Measured 2026-08-23
         * (log/hitme_setcount/run1_Bfix_20260823): over 16 lazily-registered
         * groups the build witness' yield climbed 1.08 -> 1.62 and the
         * positive control fill_all_hi decayed 74% -> 0%, so the later groups
         * were not comparable to the earlier ones. Pinned up front, every
         * group sees the identical reset. */
        if (ng_fill > 1) {
            sc_fill_list_t A;
            if (sc_fill_make(&A, &T0, g_sc_fill_k, 0, 0) == 0) {
                plat_report_say(g_rep, "\n   phase B: %d groups; %zu lines "
                                "registered for reset up front so every group "
                                "runs against the same preamble\n", ng_fill,
                                A.n);
                sc_fill_free(&A);
            }
        }
        for (int gi = 0; gi < ng_fill; gi++) {
        sc_fill_list_t F;
        char gsuf[16];
        if (ng_fill > 1) snprintf(gsuf, sizeof gsuf, "_g%d", gi);
        else             gsuf[0] = 0;
        if (sc_fill_make(&F, &T0, g_sc_fill_k, gmask, (uint32_t)gi) == 0) {
            plat_report_say(g_rep, "\n   phase B%s: %d sets x %d = %zu planned, "
                            "%zu built (short sets %d, truncated %d), fill "
                            "chunk %d, own chunk %d\n", gsuf, F.n_sets,
                            g_sc_fill_k, F.planned, F.n, F.short_sets,
                            F.truncated, g_sc_fill_chunk, g_sx_chunk);
            /* fill_count_gate (spec section 5.2). A short fill looks exactly
             * like "no aliasing", so this failing voids the WHOLE phase --
             * not just the arm that noticed. */
            if (F.truncated || F.short_sets || F.n != F.planned) {
                truncated = 1;
                plat_report_say(g_rep, "   [FAIL] fill_count_gate -- phase B "
                                "is VOID. A truncated fill reads as 'no "
                                "alias', which is the headline result\n");
            } else {
                sx_cell_t C;
                char arm[48];
                /* the lines THIS group's arms rebuild every trial: the
                 * victim's whole bucket (victim + the own_k candidates) and
                 * this group's fill */
                size_t n_sc = T0.nb + F.n;
                size_t *sc_ids = scoped ? malloc(n_sc * sizeof *sc_ids) : NULL;
                if (sc_ids) {
                    memcpy(sc_ids, T0.bucket, T0.nb * sizeof *sc_ids);
                    memcpy(sc_ids + T0.nb, F.ids, F.n * sizeof *sc_ids);
                    sc_arm_scope(sc_ids, n_sc);
                }
                snprintf(arm, sizeof arm, "fill_other_only%s", gsuf);
                sc_fill_arm(&T0, arm, &F, g_sc_fill_k, 0, ALLOC,
                            g_sc_alloc_nm, sc.reps, &C);
                /* the victim must survive EVERY group, so the worst group is
                 * the one the verdict reads */
                if (C.evict_pct > ev_other) ev_other = C.evict_pct;
                if (C.yield < 0.90) witness_ok = 0;

                snprintf(arm, sizeof arm, "fill_all_lo%s", gsuf);
                sc_fill_arm(&T0, arm, &F, g_sc_fill_k,
                            cliff - 1, ALLOC, g_sc_alloc_nm, sc.reps, &C);
                if (C.evict_pct > ev_lo) ev_lo = C.evict_pct;

                snprintf(arm, sizeof arm, "fill_all_hi%s", gsuf);
                sc_fill_arm(&T0, arm, &F, g_sc_fill_k,
                            cliff + 2, ALLOC, g_sc_alloc_nm, sc.reps, &C);
                /* the positive control must hold in EVERY group: the weakest
                 * one is what says whether the fill still allocates */
                if (ev_hi < 0.0 || C.evict_pct < ev_hi) ev_hi = C.evict_pct;

                /* the same volume of remote traffic that allocates NOTHING */
                snprintf(arm, sizeof arm, "fill_other_noalloc%s", gsuf);
                sc_fill_arm(&T0, arm, &F, g_sc_fill_k, 0,
                            NOALLOC, g_sc_noalloc_nm, sc.sreps, &C);
                if (C.evict_pct > ev_noal) ev_noal = C.evict_pct;

                /* B3 runs on the FIRST group only: it asks whether a fill of
                 * this shape allocates, and every group has the same shape */
                if (gi == 0) {
                    sc_phase_b3(&T0, &F, g_sc_fill_k, sc.sreps, g_sc_groups,
                                g_sc_sample, "fill_all_lo", &alive_rate);
                    if (nflad > 0) {
                        sc_arm_scope(NULL, 0);
                        sc_phase_b_ladder(&T0, flad, nflad, g_sc_fill_k,
                                          cliff);
                    }
                }
                sc_arm_scope(NULL, 0);
                free(sc_ids);
            }
            sc_fill_free(&F);
        }
        }
        generic_pressure = (ev_noal >= 50.0);
        noalloc_bad = (alive_rate >= 0.0 && alive_rate < 0.90);

        /* own_only_hi: the same own_k with NO cross-set fill -- the setxways
         * baseline, re-taken inside this run so the two are comparable. It is
         * the reference the fill arms are read against: own_only_hi evicting
         * while fill_all_hi does not is the fill overrunning the structure,
         * not the victim being safe. */
        { sx_cell_t C;
          if (scoped) sc_arm_scope(T0.bucket, T0.nb);
          sc_cell("B", -1, "own_only_hi", T0.id, T0.bucket + sc.V,
                  (size_t)(cliff + 2), T0.vlist, ALLOC, sc.reps,
                  g_sx_chunk, &C);
          ev_own = C.evict_pct;
          sc_fill_row(&T0, "own_only_hi", g_sc_alloc_nm, NULL,
                      g_sc_fill_k, cliff + 2, 0.0, &C,
                      C.evict_pct >= 90.0 ? "evicted" : "survived");
          plat_report_say(g_rep, "     %-20s own_k=%-3d fill=0      "
                          "evict=%5.1f%% hit=%.4f dir=%.4f\n",
                          "own_only_hi", cliff + 2, C.evict_pct,
                          C.hit, C.dir);
          sc_arm_scope(NULL, 0); }

        if (!truncated) {
            alias_found = (ev_other >= 50.0);
            shared_pool = (!alias_found && ev_lo >= 50.0);
            fill_ok = (!alias_found && !shared_pool && ev_hi >= 90.0
                       && !generic_pressure && !noalloc_bad);
            if (alias_found)
                alias_found = (sc_phase_b2(&T0, g_sc_fill_k, &alias_set) == 0)
                            ? 2 : 1;
        }
    }

    /* ================= phase C ========================================== */
    if (do_c) {
        if (g_sc_windows > 0)
            h_c += sc_phase_c1(&T0, g_sc_windows, &window_bad, &c_unresolved,
                               &c1_mask);
        if (g_sc_pool2m > 0)
            c2_cliff = sc_phase_c2(&T0, g_sc_pool2m, rlad, nrlad, &window_bad);
        if (g_sc_windows <= 0 && g_sc_pool2m <= 0) {
            plat_report_say(g_rep, "\n   phase C asked for, but neither "
                            "--sc-windows nor --sc-2m-pool was given -- "
                            "nothing to cross\n");
            window_bad = 1;
        }
    }

    /* ================= phase D: A and B on the other targets ============ */
    for (int d = 0; d < nd && do_d; d++) {
        size_t *store = malloc((size_t)SX_MAX_BUCKET * sizeof *store);
        sc_tgt_t TD;
        if (!store) { sc.oom = 1; break; }
        if (sc_tgt_open(&TD, d + 1, dcha[d], dset[d], store, SX_MAX_BUCKET, 0)
            != 0) {
            plat_report_say(g_rep, "\n   phase D target %d:%u -- bucket too "
                            "thin, skipped\n", dcha[d], dset[d]);
            free(store);
            continue;
        }
        int save_t = g_hm_target_cha, save_p = g_sx_probe_cha;
        g_hm_target_cha = TD.cha; g_sx_probe_cha = TD.cha;
        plat_report_say(g_rep, "\n   phase D target %d: cha=%d set=%u "
                        "bucket=%zu\n", d + 1, TD.cha, TD.set, TD.nb);
        sc_gates_t GD;
        sc_gates("D", &TD, ALLOC, &GD);
        if (GD.n0_gate && GD.anchor.evict_pct >= HSC_SELF_CUT) {
            int da = 0, db = 0, ds = 0, nb2 = 0;
            sc_bit_t dbits[SC_MAX_HIBITS];
            sc_phase_a("D", &TD, hb_lo, hb_hi, sc.sreps, 0, set_lo, dbits,
                       &nb2, &da, &db, &ds);
            if (g_sc_fill_k >= 1) {
                sc_fill_list_t FD;
                if (sc_fill_make(&FD, &TD, g_sc_fill_k, 0, 0) == 0) {
                    if (!FD.truncated && !FD.short_sets && FD.n == FD.planned) {
                        sx_cell_t C;
                        sc_fill_arm(&TD, "fill_other_only", &FD, g_sc_fill_k,
                                    0, ALLOC, g_sc_alloc_nm, sc.sreps, &C);
                        sc_fill_arm(&TD, "fill_all_hi", &FD, g_sc_fill_k,
                                    g_sc_fill_k + 2, ALLOC, g_sc_alloc_nm,
                                    sc.sreps, &C);
                    } else {
                        plat_report_say(g_rep, "     [FAIL] fill_count_gate "
                                        "on target %d\n", d + 1);
                    }
                    sc_fill_free(&FD);
                }
            }
        } else {
            plat_report_say(g_rep, "     target %d gates failed -- its rows "
                            "are recorded but do NOT bind\n", d + 1);
        }
        g_hm_target_cha = save_t; g_sx_probe_cha = save_p;
        free(store);
    }

done:
    if (rm_on) {
        rm_pool_stop();
        memset(&g_rm_ctx, 0, sizeof g_rm_ctx);
        for (int i = 0; i < nholder; i++)
            plat_cpu_prefetch_restore(holders[i], pf_hold[i]);
    }
    sx_env_close(&E);
    int dmesg1 = hm_dmesg_foreign();

    /* ---- the verdict ---------------------------------------------------- */
    /* sc_phase_a2() rewrites an in-index bit's verdict to HSC_BIT_FOLDED
     * BEFORE h_a is incremented, so h_a already excludes the folded ones --
     * `folds` is reported, never subtracted again. */
    int h_a_net = h_a;
    const char *ver;
    if (E.dmesg0 >= 0 && dmesg1 >= 0 && dmesg1 > E.dmesg0) ver = "contaminated";
    else if (sc.oom)                       ver = "alloc_failed";
    else if (E.smatch_pct < 0.95 || split_bad) ver = "bad_addr_map";
    else if (!gates_ok)                    ver = "victim_gate_failed";
    else if (sc.empty_pct > 5.0)           ver = "empty_noisy";
    else if (!witness_ok)                  ver = "bad_cha_witness";
    else if (!anchor_ok)                   ver = "flat_same_set";
    else if (truncated)                    ver = "fill_truncated";
    else if (generic_pressure)             ver = "generic_pressure";
    else if (noalloc_bad)                  ver = "fill_noalloc";
    else if (window_bad)                   ver = "bad_window_map";
    else if (broken)                       ver = "flip_build_broken";
    else if (alias_found)                  ver = "alias_found";
    else if (shared_pool)                  ver = "shared_pool";
    else if (c_unresolved)                 ver = "index_finer_unresolved";
    else if (h_a_net > 0 || h_c > 0)       ver = "index_finer";
    else if (do_a && do_b && fill_ok == 1) ver = "set_count_ok";
    else                                   ver = "set_count_partial";

    int report_classes = (!strcmp(ver, "set_count_ok")
                          || !strcmp(ver, "index_finer"));
    uint64_t classes = hsc_classes(sc.nbits, h_a_net, h_c);

    plat_report_kv(g_rep, "design_spec",
                   "doc/specs/2026-08-22-hitme-set-count-ds.zh.md");
    plat_report_kv(g_rep, "mode", "hitme_setcount");
    plat_report_kv(g_rep, "construction", "%s", g_sc_construct);
    plat_report_kv(g_rep, "phases", "%s", g_sc_phases);
    plat_report_kv(g_rep, "hi_bits", "%d-%d", hb_lo, hb_hi);
    plat_report_kv_int(g_rep, "sc_k", g_sc_k);
    plat_report_kv_int(g_rep, "fill_k", g_sc_fill_k);
    plat_report_kv_int(g_rep, "fill_chunk", g_sc_fill_chunk);
    plat_report_kv_int(g_rep, "fill_groups", g_sc_fill_groups);
    plat_report_kv(g_rep, "reset_scope", "%s", g_sc_rscope);
    plat_report_kv_int(g_rep, "own_chunk", g_sx_chunk);
    plat_report_kv_int(g_rep, "pool_pages_2m", g_sc_pool2m);
    plat_report_kv_int(g_rep, "extra_windows_1g", g_sc_windows);
    /* spec section 7 / 9.4: reserving 1 GiB hugepages is a SYSTEM STATE
     * change and this run does not undo it, so the run has to record what it
     * found. Read, never written. */
    { long long nrh = -1;
      FILE *hf = fopen("/sys/devices/system/node/node0/hugepages/"
                       "hugepages-1048576kB/nr_hugepages", "r");
      if (hf) { if (fscanf(hf, "%lld", &nrh) != 1) nrh = -1; fclose(hf); }
      plat_report_kv_int(g_rep, "nr_hugepages_1g_node0_before", nrh); }
    plat_report_kv_int(g_rep, "random_seed", (long long)g_sc_seed);
    plat_report_kv_int(g_rep, "msr_1a4_before_run", pf_h);
    plat_report_kv_int(g_rep, "msr_1a4_before_run_req_cpu", pf_r);
    plat_report_kv_int(g_rep, "target_cha", T0.cha);
    plat_report_kv_int(g_rep, "target_set", (long long)T0.set);
    plat_report_kv_int(g_rep, "window_base_pa", (long long)E.pa0);
    plat_report_kv_int(g_rep, "bucket_lines", (long long)T0.nb);
    plat_report_kv_int(g_rep, "reset_lines", (long long)sc.nreset);
    plat_report_kv_int(g_rep, "set_index_bits", sc.nbits);
    plat_report_kv(g_rep, "set_bits_source", "%s", set_src);
    plat_report_kv_dbl(g_rep, "sample_cha_match", E.smatch_pct);
    plat_report_kv_bool(g_rep, "prefetch_disabled", 1);
    plat_report_kv_int(g_rep, "h_a", h_a_net);
    plat_report_kv_int(g_rep, "h_c", h_c);
    plat_report_kv_int(g_rep, "folded_bits", folds);
    plat_report_kv_int(g_rep, "ambiguous_bits", amb);
    plat_report_kv_dbl(g_rep, "fill_other_only_evict_pct", ev_other);
    plat_report_kv_dbl(g_rep, "fill_all_lo_evict_pct", ev_lo);
    plat_report_kv_dbl(g_rep, "fill_all_hi_evict_pct", ev_hi);
    plat_report_kv_dbl(g_rep, "own_only_hi_evict_pct", ev_own);
    plat_report_kv_dbl(g_rep, "fill_other_noalloc_evict_pct", ev_noal);
    plat_report_kv_dbl(g_rep, "b3_alive_rate", alive_rate);
    /* What the alive_rate gate is REALLY about: a set only presents
     * fill_k x alive_rate LIVE entries to the victim, and it has to present
     * at least the cliff for an alias to be visible at all. */
    plat_report_kv_dbl(g_rep, "b3_live_entries_per_set",
                       alive_rate >= 0.0 ? alive_rate * g_sc_fill_k : -1.0);
    plat_report_kv_int(g_rep, "own_set_cliff",
                       g_sc_cliff > 0 ? g_sc_cliff : g_sc_fill_k);
    plat_report_kv(g_rep, "verdict", "%s", ver);
    if (report_classes)
        plat_report_kv_int(g_rep, "apparent_classes_per_cha",
                           (long long)classes);

    plat_report_say(g_rep, "\n   VERDICT: %s\n", ver);
    plat_report_say(g_rep, "   phase A: h_A=%d (%d folded, %d ambiguous, %d "
                    "build-broken, %d split-gate failures) over PA[%d:%d]\n",
                    h_a_net, folds, amb, broken, split_bad, hb_hi, hb_lo);
    if (do_b)
        plat_report_say(g_rep, "   phase B: fill_other_only=%.1f%% "
                        "fill_all_lo=%.1f%% fill_all_hi=%.1f%% "
                        "own_only_hi=%.1f%% noalloc=%.1f%% alive_rate=%.3f "
                        "(= %.1f LIVE entries per filled set, against a cliff "
                        "of %d)\n", ev_other, ev_lo, ev_hi, ev_own, ev_noal,
                        alive_rate,
                        alive_rate >= 0.0 ? alive_rate * g_sc_fill_k : -1.0,
                        g_sc_cliff > 0 ? g_sc_cliff : g_sc_fill_k);
    if (do_c)
        plat_report_say(g_rep, "   phase C: h_C=%d unresolved_masks=%d "
                        "first_mask=0x%llx c2_cliff=%d\n", h_c, c_unresolved,
                        (unsigned long long)c1_mask, c2_cliff);
    if (report_classes)
        plat_report_say(g_rep, "   apparent_classes_per_cha = %llu = "
                        "2^(%d + %d + %d).  This is a count of APPARENT "
                        "CONFLICT CLASSES, not of HitMe sets, and it must not "
                        "be multiplied into a capacity here\n",
                        (unsigned long long)classes, sc.nbits, h_a_net, h_c);
    else
        plat_report_say(g_rep, "   apparent_classes_per_cha NOT reported: %s\n",
                        ver);

    if (g_out_dir) {
        char p[1024];
        snprintf(p, sizeof p, "%s/summary.md", g_out_dir);
        FILE *f = fopen(p, "w");
        if (f) {
            fprintf(f, "# HitMe set count -- apparent conflict classes per CHA\n\n"
                    "spec: doc/specs/2026-08-22-hitme-set-count-ds.zh.md\n\n"
                    "The unit below is **apparent conflict classes per CHA** --"
                    " what the eviction oracle's conflict relation "
                    "distinguishes. It is NOT a count of HitMe sets (any "
                    "structure sharing an index with HitMe makes the same "
                    "relation, and the attribution belongs to "
                    "`doc/opened_issues/sf_hitme_shared_structure.md`), and it "
                    "must not be multiplied by the setxways way count into a "
                    "capacity.\n\n"
                    "window_base_pa=0x%llx node=%d home_cpu=%d req_cpu=%d\n\n"
                    "map: base_cha=%d nslice=%d linear=%d (%d/%d random) "
                    "set=PA[%d:%d] source=%s\n\n"
                    "target: cha=%d set=%u bucket=%zu victims=%u reps=%d "
                    "screen_reps=%d  reset_lines=%zu\n\n"
                    "phases=%s  hi_bits=PA[%d:%d]  sc_k=%d  fill_k=%d  "
                    "fill_chunk=%d  own_chunk=%d  seed=0x%016llx\n\n"
                    "**verdict = %s**\n\n",
                    (unsigned long long)E.pa0, g_node, g_home_cpu, g_req_cpu,
                    E.M.base_cha, E.M.nslice, E.M.linear, E.rok, E.rtested,
                    set_hi, set_lo, set_src, T0.cha, T0.set, T0.nb, V,
                    sc.reps, sc.sreps, sc.nreset, g_sc_phases, hb_hi, hb_lo,
                    g_sc_k, g_sc_fill_k, g_sc_fill_chunk, g_sx_chunk,
                    (unsigned long long)g_sc_seed, ver);
            if (report_classes)
                fprintf(f, "**apparent_classes_per_cha = %llu = "
                        "2^(%d + h_A %d + h_C %d)**\n\n",
                        (unsigned long long)classes, sc.nbits, h_a_net, h_c);
            else
                fprintf(f, "The class count is NOT reported: `%s`. The tables "
                        "below are the measurement.\n\n", ver);

            fprintf(f, "## Phase A -- PA[%d:%d]\n\n"
                    "| bit | flip evict%% | self evict%% | n(same half) | "
                    "n(other half) | verdict | folded into |\n"
                    "|---|---|---|---|---|---|---|\n", hb_hi, hb_lo);
            for (int i = 0; i < n_bits; i++)
                fprintf(f, "| %d | %.1f | %.1f | %zu | %zu | %s | %d |\n",
                        bits[i].bit, bits[i].flip, bits[i].self, bits[i].n0,
                        bits[i].n1, hsc_bit_verdict_name(bits[i].v),
                        bits[i].fold_bit);
            if (n_bp2) {
                fprintf(f, "\nSecond basepoint (h_A = %d there, %d ambiguous, "
                        "%d build-broken):\n\n"
                        "| bit | flip evict%% | self evict%% | verdict |\n"
                        "|---|---|---|---|\n", bp2_h_a, bp2_amb, bp2_broken);
                for (int i = 0; i < n_bp2; i++)
                    fprintf(f, "| %d | %.1f | %.1f | %s |\n", bp2bits[i].bit,
                            bp2bits[i].flip, bp2bits[i].self,
                            hsc_bit_verdict_name(bp2bits[i].v));
            }

            if (do_b) {
                fprintf(f, "\n## Phase B -- the complement fill\n\n"
                        "One arm covers all %u nonzero masks over PA[%d:%d], "
                        "including the Hamming-weight >= 3 vectors the "
                        "82-mask flip scan could not exclude.\n\n"
                        "| arm | own_k | evict%% | reading |\n|---|---|---|---|\n"
                        "| fill_other_only | 0 | %.1f | survive => no other "
                        "class shares the victim's physical set |\n"
                        "| fill_all_lo | %d | %.1f | survive => filling the "
                        "other sets does not steal the victim's own |\n"
                        "| fill_all_hi | %d | %.1f | positive control at the "
                        "same scale |\n"
                        "| own_only_hi | %d | %.1f | the setxways baseline, "
                        "re-taken inside this run |\n"
                        "| fill_other_noalloc | 0 | %.1f | same traffic, no "
                        "entry |\n\n"
                        "B3 candidate self-oracle: alive_rate = %.3f "
                        "(>= 0.90 means this CHA really held that many "
                        "entries at one instant).\n\n",
                        (sc.nsets ? sc.nsets - 1u : 0u), set_hi, set_lo,
                        ev_other, g_sc_fill_k - 1, ev_lo, g_sc_fill_k + 2,
                        ev_hi, g_sc_fill_k + 2, ev_own, ev_noal, alive_rate);
                if (alias_found)
                    fprintf(f, "**Alias found**: set %u (%s by the "
                            "single-set arm).\n\n", alias_set,
                            alias_found == 2 ? "confirmed" : "NOT confirmed");
            }
            if (do_c)
                fprintf(f, "\n## Phase C -- PA[30+]\n\n"
                        "h_C = %d, unresolved multi-bit masks = %d, first "
                        "flat mask = 0x%llx, C2 pool cliff at K = %d.\n\n"
                        "A flat window pair says only that AT LEAST ONE bit "
                        "of its `hi_xor_mask` is in the index -- the mask is "
                        "the kernel's, not ours (spec section 10).\n\n",
                        h_c, c_unresolved, (unsigned long long)c1_mask,
                        c2_cliff);
            fprintf(f, "\n## Blind spots\n\n"
                    "See the spec's section 10. The three that bite hardest "
                    "here: phase A can only exclude high-bit participation "
                    "that a single-bit flip makes visible; phase B's "
                    "\"survive\" is a survive at ONE fill depth and ONE build "
                    "duration; and a conflict class is not a physical "
                    "structure.\n");
            fclose(f);
        }
        snprintf(p, sizeof p, "%s/verdict.json", g_out_dir);
        FILE *j = fopen(p, "w");
        if (j) {
            fprintf(j, "{\"mode\": \"hitme_setcount\", \"design_spec\": "
                    "\"doc/specs/2026-08-22-hitme-set-count-ds.zh.md\", "
                    "\"verdict\": \"%s\", \"phases\": \"%s\", "
                    "\"set_index_bits\": %d, \"h_a\": %d, \"h_c\": %d, "
                    "\"folded_bits\": %d, \"ambiguous_bits\": %d, "
                    "\"build_broken_bits\": %d, \"split_gate_failures\": %d, ",
                    ver, g_sc_phases, sc.nbits, h_a_net, h_c, folds, amb,
                    broken, split_bad);
            if (report_classes)
                fprintf(j, "\"apparent_classes_per_cha\": %llu, ",
                        (unsigned long long)classes);
            else
                fprintf(j, "\"apparent_classes_per_cha\": null, ");
            fprintf(j, "\"in_index_bits\": [");
            int first = 1;
            for (int i = 0; i < n_bits; i++)
                if (bits[i].v == HSC_BIT_INDEX) {
                    fprintf(j, "%s%d", first ? "" : ", ", bits[i].bit);
                    first = 0;
                }
            fprintf(j, "], \"folded\": [");
            first = 1;
            for (int i = 0; i < n_bits; i++)
                if (bits[i].v == HSC_BIT_FOLDED) {
                    fprintf(j, "%s{\"bit\": %d, \"into\": %d}",
                            first ? "" : ", ", bits[i].bit, bits[i].fold_bit);
                    first = 0;
                }
            fprintf(j, "], \"fill_k\": %d, \"fill_other_only_evict_pct\": %.1f,"
                    " \"fill_all_lo_evict_pct\": %.1f, "
                    "\"fill_all_hi_evict_pct\": %.1f, "
                    "\"own_only_hi_evict_pct\": %.1f, "
                    "\"fill_other_noalloc_evict_pct\": %.1f, "
                    "\"b3_alive_rate\": %.3f, \"alias_found\": %s, "
                    "\"alias_set\": %d, \"shared_pool\": %s, "
                    "\"fill_truncated\": %s, \"c1_first_flat_mask\": %llu, "
                    "\"c1_unresolved\": %d, \"c2_cliff_k\": %d, "
                    "\"target_cha\": %d, \"target_set\": %u, "
                    "\"bucket_lines\": %zu, \"reset_lines\": %zu, "
                    "\"sample_cha_match\": %.4f, \"empty_pct\": %.1f, "
                    "\"contaminated\": %s}\n",
                    g_sc_fill_k, ev_other, ev_lo, ev_hi, ev_own, ev_noal,
                    alive_rate, alias_found ? "true" : "false",
                    alias_found ? (int)alias_set : -1,
                    shared_pool ? "true" : "false",
                    truncated ? "true" : "false",
                    (unsigned long long)c1_mask, c_unresolved, c2_cliff,
                    T0.cha, T0.set, T0.nb, sc.nreset, E.smatch_pct,
                    sc.empty_pct, (!strcmp(ver, "contaminated")) ? "true" : "false");
            fclose(j);
        }
        snprintf(p, sizeof p, "%s/addr_map.txt", g_out_dir);
        plat_addr_map_save(&E.M, p);
    }

    if (sc.hib)  fclose(sc.hib);
    if (sc.fill) fclose(sc.fill);
    if (sc.orc)  fclose(sc.orc);
    if (sc.xwin) fclose(sc.xwin);
    if (sc.bcha) fclose(sc.bcha);
    if (g_sx_csv_reps) { fclose(g_sx_csv_reps); g_sx_csv_reps = NULL; }
    free(sc.reset); free(sc.seen);
    memset(&g_sc_ctx, 0, sizeof g_sc_ctx);
    return 0;
}

int main(int argc, char *argv[])
{
    exp_ctx_t *ctx = exp_init(argc, argv, "hitme_warm_cold_probe",
                              "HitMe construction search, warm/cold cuts, "
                              "PMON-oracle smoke (--pmon-smoke)",
                              OPTS, &PRE);
    if (!ctx) return 1;
    g_rep = ctx->rep;

    /* console + stderr mirror into raw/run.log so the run dir carries the full
     * log (spec §2); only in --out-dir mode */
    if (ctx->out_dir) {
        FILE *rf = plat_report_raw(g_rep, "run.log");
        if (rf) {
            dup2(fileno(rf), 1); dup2(fileno(rf), 2);
            setvbuf(stdout, NULL, _IOLBF, 0);
        }
    }
    int rc = 1;
    uint64_t *ticks = NULL;
    char *lines = NULL; size_t lines_bytes = 0;
    char *thr = NULL;   size_t thr_bytes = 0;

    if (g_step1_local) g_step1 = 1;      /* --step1-local implies --step1
                                            (the historical CLI behaviour) */
    if (g_hm_vkill_flush) g_hm_vkill = 1;  /* the flush variant is a kill too */
    if (g_step1) g_arm_sel = g_step1_local
        ? "warm_l_fwd,cold_l_flush"       /* Case B: local requester       */
        : "warm_e_fwd,cold_e_flush";      /* Case A: remote, dir-matched   */
    if ((g_hm_size || g_hm_ways || g_hm_oracle || g_sx || g_ms || g_rm || g_sc)
        && (g_pmon_smoke || g_step1)) {
        fprintf(stderr, "--hitme-size/--hitme-ways/--hitme-cand-oracle/"
                "--hitme-setxways/--hitme-maskscan/--hitme-remote-m/"
                "--hitme-setcount are exclusive with --pmon-smoke/--step1\n");
        goto out_ctx;
    }
    if (g_hm_size + g_hm_ways + g_hm_oracle + g_sx + g_ms + g_rm + g_sc > 1) {
        fprintf(stderr, "pick ONE of --hitme-size / --hitme-ways / "
                "--hitme-cand-oracle / --hitme-setxways / "
                "--hitme-maskscan / --hitme-remote-m / --hitme-setcount\n");
        goto out_ctx;
    }
    /* Any NUMA node, not just 0/1: with SNC on this box has four (two per
     * socket), and the home PACKAGE is derived from the node's own cpus
     * below rather than assumed equal to the node id. */
    if (g_node < 0 || g_node > numa_max_node()) {
        fprintf(stderr, "--node must be 0..%d\n", numa_max_node());
        goto out_ctx; }
    if (g_nlines < 1 || g_rounds < 1) { fprintf(stderr, "--lines/--rounds must be >=1\n"); goto out_ctx; }
    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); goto out_ctx; }
    /* host_timer_calibrate() already ran inside exp_init (exp.h step 3). */

    if (ctx->dry_run) {
        plat_report_say(g_rep, "[dry-run] pmon_smoke=%d step1=%d step1_local=%d "
                        "arm=%s node=%d home_cpu=%d req_cpu=%d lines=%d rounds=%d "
                        "evict_mb=%d thrash_lines=%d\n",
                        g_pmon_smoke, g_step1, g_step1_local, g_arm_sel, g_node,
                        g_home_cpu, g_req_cpu, g_nlines, g_rounds, g_evict_mb,
                        g_thrash_lines);
        if (g_ms) {
            plat_report_say(g_rep, "[dry-run] hitme-maskscan: target-cha=%d "
                            "target-set=%d basepoint2-set=%d map-in=%s "
                            "set-bits=%s mask-k=%d mask-reps=%d "
                            "mask-screen-reps=%d mask-list=%s phases=%s "
                            "mask-kladder=%s build-cha-event=%s chunk=%d "
                            "victims=%d\n",
                            g_hm_target_cha, g_sx_set, g_ms_bp2,
                            g_sx_map_in ? g_sx_map_in : "(none)", g_sx_setbits,
                            g_ms_k, g_ms_reps, g_ms_sreps,
                            g_ms_list ? g_ms_list : "(single bits)",
                            g_ms_phases,
                            g_ms_kladder ? g_ms_kladder : "(off)",
                            g_sx_wit_evt, g_sx_chunk, g_hm_victims);
            rc = 0;
            if (g_ms_list) {
                uint32_t mv[MS_MAX_MASKS];
                /* the widest domain a --set-bits/--map-in range can give */
                if (msgf_parse_masks(g_ms_list, mv, MS_MAX_MASKS, MSGF_MAX_BITS,
                                     "--mask-list") < 0) rc = 1;
            }
            if (g_ms_kladder) {
                int a, b;
                if (sscanf(g_ms_kladder, "%d:%d", &a, &b) != 2 || b <= a) {
                    fprintf(stderr, "--mask-kladder wants lo:hi with hi > lo\n");
                    rc = 1;
                }
            }
        } else if (g_rm) {
            plat_report_say(g_rep, "[dry-run] hitme-remote-m: rm-phases=%s "
                            "holder-cpus=%s cand-sample=%d alloc-ladder=%s "
                            "dram-press=%s press-mb=%d press-ms=%d "
                            "target-cha=%d target-set=%d map-in=%s "
                            "set-bits=%s k-ladder=%s controls=%s "
                            "build-cha-event=%s chunk=%d victims=%d "
                            "trials=%d mask-k=%d mask-reps=%d "
                            "mask-screen-reps=%d phases=%s\n",
                            g_rm_phases,
                            g_rm_holders ? g_rm_holders : "(far pkg, first 4 "
                                                          "after --req-cpu)",
                            g_rm_sample, g_rm_kalloc, g_rm_press,
                            g_rm_press_mb, g_rm_press_ms, g_hm_target_cha,
                            g_sx_set, g_sx_map_in ? g_sx_map_in : "(none)",
                            g_sx_setbits, g_sx_ladder, g_sx_ctrls,
                            g_sx_wit_evt, g_sx_chunk, g_hm_victims,
                            g_hm_trials, g_ms_k, g_ms_reps, g_ms_sreps,
                            g_ms_phases);
            uint64_t tmp[HM_MAX_SWEEP];
            rc = 0;
            if (hm_parse_u64_list(g_rm_kalloc, tmp, HM_MAX_SWEEP,
                                  "--alloc-ladder") < 0) rc = 1;
            if (hm_parse_u64_list(g_rm_press, tmp, HM_MAX_SWEEP,
                                  "--dram-press") < 0) rc = 1;
            { uint64_t lad[SX_MAX_LADDER];
              if (hm_parse_u64_list(g_sx_ladder, lad, SX_MAX_LADDER,
                                    "--k-ladder") < 0) rc = 1; }
            if (g_rm_sample < 3 || g_rm_sample > SX_MAX_VICT) {
                fprintf(stderr, "--cand-sample must be 3..%d\n", SX_MAX_VICT);
                rc = 1;
            }
        } else if (g_sc) {
            plat_report_say(g_rep, "[dry-run] hitme-setcount: sc-construct=%s "
                            "sc-phases=%s "
                            "sc-hibits=%s sc-k=%d sc-rand-ladder=%s "
                            "sc-fill-k=%d sc-fill-chunk=%d sc-fill-ladder=%s "
                            "sc-sample=%d sc-groups=%d sc-windows=%d "
                            "sc-2m-pool=%d sc-reps=%d sc-screen-reps=%d "
                            "sc-targets=%s target-cha=%d target-set=%d "
                            "map-in=%s set-bits=%s build-cha-event=%s "
                            "setx-chunk=%d victims=%d\n",
                            g_sc_construct, g_sc_phases, g_sc_hibits, g_sc_k, g_sc_randlad,
                            g_sc_fill_k, g_sc_fill_chunk,
                            g_sc_fillladder ? g_sc_fillladder : "(off)",
                            g_sc_sample, g_sc_groups, g_sc_windows,
                            g_sc_pool2m, g_sc_reps, g_sc_sreps,
                            g_sc_targets ? g_sc_targets : "(none)",
                            g_hm_target_cha, g_sx_set,
                            g_sx_map_in ? g_sx_map_in : "(none)", g_sx_setbits,
                            g_sx_wit_evt, g_sx_chunk, g_hm_victims);
            uint64_t tmp[SC_MAX_LADDER];
            rc = 0;
            if (hm_parse_u64_list(g_sc_randlad, tmp, SC_MAX_LADDER,
                                  "--sc-rand-ladder") < 0) rc = 1;
            if (g_sc_fillladder
                && hm_parse_u64_list(g_sc_fillladder, tmp, SC_MAX_LADDER,
                                     "--sc-fill-ladder") < 0) rc = 1;
            { int lo, hi;
              if (sscanf(g_sc_hibits, "%d-%d", &lo, &hi) != 2 || hi < lo) {
                  fprintf(stderr, "--sc-hibits wants lo-hi\n"); rc = 1; } }
            { int c[SC_MAX_TGT]; uint32_t st[SC_MAX_TGT];
              if (sc_parse_targets(g_sc_targets, c, st, SC_MAX_TGT) < 0)
                  rc = 1; }
            if (!sx_has(g_sc_phases, "A") && !sx_has(g_sc_phases, "B")
                && !sx_has(g_sc_phases, "C") && !sx_has(g_sc_phases, "D")) {
                fprintf(stderr, "--sc-phases matched nothing (A,B,C,D)\n");
                rc = 1;
            }
            /* the same refusal the real run makes, so `make check` can smoke
             * it without root: --sc-fill-k is a MEASURED upstream result and
             * has no default (spec section 9.3) */
            if ((sx_has(g_sc_phases, "B") || sx_has(g_sc_phases, "D"))
                && g_sc_fill_k < 1) {
                fprintf(stderr, "--sc-fill-k is MANDATORY for phase B (the "
                        "setxways cliff; no default on purpose)\n");
                rc = 1;
            }
            if (g_sc_windows < 0 || g_sc_windows > SC_MAX_WIN) {
                fprintf(stderr, "--sc-windows must be 0..%d\n", SC_MAX_WIN);
                rc = 1;
            }
        } else if (g_sx) {
            plat_report_say(g_rep, "[dry-run] hitme-setxways: target-cha=%d "
                            "target-set=%d map-in=%s set-bits=%s k-ladder=%s "
                            "build-cha-event=%s share-gate=%.2f controls=%s "
                            "chunk=%d victims=%d trials=%d\n",
                            g_hm_target_cha, g_sx_set,
                            g_sx_map_in ? g_sx_map_in : "(none)", g_sx_setbits,
                            g_sx_ladder, g_sx_wit_evt, g_sx_gate, g_sx_ctrls,
                            g_sx_chunk, g_hm_victims, g_hm_trials);
            uint64_t lad[SX_MAX_LADDER];
            rc = hm_parse_u64_list(g_sx_ladder, lad, SX_MAX_LADDER,
                                   "--k-ladder") < 0 ? 1 : 0;
        } else if (g_hm_size || g_hm_ways || g_hm_oracle) {
            int fams[HM_F_N], arms[HM_A_N];
            int n_fams = hm_pick_fams(fams);
            int n_arms = hm_pick_arms(arms);
            int nsw = hm_parse_u64_list(g_hm_sweep, g_hm_sw, HM_MAX_SWEEP,
                                        "--sweep");
            plat_report_say(g_rep, "[dry-run] hitme-%s: family=%s "
                            "candidate-arm=%s sweep=%s trials=%d victims=%d "
                            "pool-lines=%d target-cha=%d candidate-evict=%d "
                            "(%d families x %d arms x %d sweep points)\n",
                            g_hm_ways ? "ways" : "size", g_hm_family, g_hm_carm,
                            g_hm_sweep, g_hm_trials, g_hm_victims,
                            g_hm_pool_lines, g_hm_target_cha, g_hm_cand_evict,
                            n_fams, n_arms, nsw);
            rc = (n_fams < 0 || n_arms < 0 || nsw < 0) ? 1 : 0;
        } else {
            rc = 0;
        }
        goto out_ctx;
    }

    /* The home PACKAGE is the socket the home NODE's memory lives on -- not
     * the node id. With SNC on this box has four nodes on two sockets
     * (0,1 -> pkg0; 2,3 -> pkg1), so `g_home_pkg = g_node` was only ever
     * right for --node 0: --node 2 asked for a package that does not exist
     * and died on the mismatch check below, and --node 1 would have paired
     * socket-0 memory with a socket-1 "home" cpu. Derive it from the node's
     * own cpus instead. */
    {
        int hp = -1;
        struct bitmask *cm = numa_allocate_cpumask();
        if (cm && numa_node_to_cpus(g_node, cm) == 0)
            for (unsigned c = 0; c < cm->size && hp < 0; c++)
                if (numa_bitmask_isbitset(cm, c)) hp = plat_cpu_pkg((int)c);
        if (cm) numa_free_cpumask(cm);
        if (hp < 0) {
            fprintf(stderr, "--node %d: cannot resolve its package\n", g_node);
            goto out_ctx;
        }
        g_home_pkg = hp;
    }
    g_home_cpu = g_home_cpu >= 0 ? g_home_cpu : plat_cpu_first_of_pkg(g_home_pkg);
    g_req_cpu  = g_req_cpu  >= 0 ? g_req_cpu  : plat_cpu_first_of_pkg(1 - g_home_pkg);
    if (g_home_cpu < 0 || g_req_cpu < 0) {
        fprintf(stderr, "cannot find cpus for both packages\n"); goto out_ctx; }
    if (plat_cpu_pkg(g_home_cpu) != g_home_pkg || plat_cpu_pkg(g_req_cpu) == g_home_pkg) {
        fprintf(stderr, "cpu/package mismatch: home-cpu%d pkg%d (want %d), "
                "req-cpu%d pkg%d (want !=%d)\n", g_home_cpu, plat_cpu_pkg(g_home_cpu),
                g_home_pkg, g_req_cpu, plat_cpu_pkg(g_req_cpu), g_home_pkg);
        goto out_ctx;
    }
    int req_pkg = plat_cpu_pkg(g_req_cpu);
    /* the RESOLVED cpus, not the -1 "auto" defaults exp_init recorded */
    plat_report_kv_int(g_rep, "home_cpu_resolved", g_home_cpu);
    plat_report_kv_int(g_rep, "req_cpu_resolved", g_req_cpu);

    /* One CHA-PMON owner per process (the boxes are global hardware). */
    if (plat_cpu_first_of_pkg(1) < 0) { fprintf(stderr, "need 2 sockets\n"); goto out_ctx; }
    g_cha = plat_cha_open(MAX_SOCKETS);
    if (!g_cha) {
        fprintf(stderr, "open msr cpu%d failed (sudo? modprobe msr?)\n",
                plat_cpu_first_of_pkg(0));
        goto out_ctx;
    }
    g_nsock = MAX_SOCKETS;

    /* Both participating cores get ONE pin+ramp before any measurement: an
     * un-ramped requester inflates every TSC sample, and an un-ramped holder
     * answers the cross-socket snoop at DRAM class (plat_cpu.h trap a). The
     * per-sweep ramp below covers re-parking after an evict step. */
    { uint64_t fh = plat_cpu_pin_and_ramp(g_home_cpu);
      uint64_t fr = plat_cpu_pin_and_ramp(g_req_cpu);
      fprintf(stderr, "[freq] ramp floors ns: home_cpu%d=%lu req_cpu%d=%lu "
              "(<=26 = turbo-class, 44+ = downclocked, distrust)\n",
              g_home_cpu, (unsigned long)host_tsc_to_ns(fh),
              g_req_cpu,  (unsigned long)host_tsc_to_ns(fr)); }

    /* which arms run (exact comma-separated names; strstr would make
     * "warm_e" swallow "warm_e_fwd"). --pmon-smoke uses its fixed case set. */
    int run[HB_MAX_ARMS]; int n_run = 0;
    memset(run, 0, sizeof(run));
    if (!g_pmon_smoke) {
        if (!strcmp(g_arm_sel, "all")) {
            for (int a = 0; a < NUM_ARMS; a++) run[a] = 1;
            n_run = NUM_ARMS;
        } else {
            char *sel = strdup(g_arm_sel);
            for (char *tok = strtok(sel, ","); tok; tok = strtok(NULL, ",")) {
                int found = 0;
                for (int a = 0; a < NUM_ARMS; a++)
                    if (!strcmp(tok, ARMS[a].name)) { if (!run[a]) n_run++; run[a] = 1; found = 1; }
                if (!found) { fprintf(stderr, "unknown arm: %s\n", tok); free(sel); goto out_ctx; }
            }
            free(sel);
        }
        if (!n_run) { fprintf(stderr, "--arm matched nothing\n"); goto out_ctx; }
    }

    /* target lines: virgin slice per (arm-run-index, pass, round), home-homed;
     * one line per 4 KiB page (see line_at) so a slice is nlines PAGES.
     * step 0 walks NUM_PASSES passes, step 1 walks S1_NUM_PASSES — size for
     * whichever is larger or run_step1 runs off the end of the buffer.
     * --pmon-smoke walks 4 cases x SM_N_PASSES passes. */
    unsigned n_pass = (NUM_PASSES > S1_NUM_PASSES) ? NUM_PASSES : S1_NUM_PASSES;
    lines_bytes = g_pmon_smoke
        ? (size_t)4 * SM_N_PASSES * g_rounds * g_nlines * PAGE_SIZE
        : g_hm_size
            ? (size_t)HM_A_N * HM_MAX_SWEEP * HM_MAX_TRIALS
              * (unsigned)g_hm_victims * PAGE_SIZE
        : ((g_hm_ways || g_hm_oracle || g_sx || g_ms || g_rm || g_sc) ? 0
                     : (size_t)n_run * n_pass * g_rounds * g_nlines * PAGE_SIZE);
    lines = lines_bytes ? numa_alloc_onnode(lines_bytes, g_node) : NULL;
    if (!lines && lines_bytes) { fprintf(stderr, "numa_alloc_onnode(lines) failed\n"); goto out_ctx; }
    /* thrash conflict lines (cold_s_thrash only), also home-homed */
    int need_thrash = 0;
    if (!g_pmon_smoke)
        for (int a = 0; a < NUM_ARMS; a++) if (run[a] && ARMS[a].uses_thrash) need_thrash++;
    thr_bytes = (size_t)need_thrash * NUM_PASSES * g_rounds * g_thrash_lines * LINE_SIZE;
    if (thr_bytes) {
        thr = numa_alloc_onnode(thr_bytes, g_node);
        if (!thr) { fprintf(stderr, "numa_alloc_onnode(thrash) failed\n"); goto out_ctx; }
    }
    /* evict buffers (> per-socket LLC) on each socket that self-evicts.
     * Prefault each one FROM ITS OWN SOCKET's cpu and prefer hugepages: with
     * 4 KiB pages faulted by an unpinned main thread, the buffer's PAGE
     * TABLES landed on the other socket, and evict_hard's ~1.5 M TLB misses
     * became thousands of remote PTE reads at the home — enough ambient
     * "reads without RspFwdI*" (Table 2-86 DEALLOCATE) to wipe the very
     * HitMe entries the build had just allocated. */
    g_evict_bytes = (size_t)g_evict_mb * 1024 * 1024;
    for (int pkg = 0; pkg < g_nsock; pkg++) {
        int own_cpu  = pkg == g_home_pkg ? g_home_cpu : g_req_cpu;
        int pkg_node = numa_node_of_cpu(own_cpu);
        /* SNC-interleaved by default (--evict-one-node restores the old
         * single-node buffer): with SNC on, a socket's LLC is split into two
         * ~16-CHA clusters and an address only indexes the cluster its NODE
         * belongs to. A single-node evict buffer therefore cannot reach half
         * the socket's LLC slices no matter how large it is — measured
         * 2026-08-16: raising --evict-mb 96 -> 512 left a ~52 ns per-op p10
         * (requester-cache hits) in pmon-smoke cases A/B unchanged. Spreading
         * the buffer over every node of the socket restores full coverage. */
        if (!g_evict_one_node) {
            struct bitmask *nm = numa_allocate_nodemask();
            if (!nm) { fprintf(stderr, "nodemask alloc failed\n"); goto out_ctx; }
            for (int nd = 0; nd <= numa_max_node(); nd++) {
                struct bitmask *cm = numa_allocate_cpumask();
                if (!cm) break;
                if (numa_node_to_cpus(nd, cm) == 0)
                    for (unsigned c = 0; c < cm->size; c++)
                        if (numa_bitmask_isbitset(cm, c)
                            && plat_cpu_pkg((int)c) == pkg) {
                            numa_bitmask_setbit(nm, nd); break;
                        }
                numa_free_cpumask(cm);
            }
            g_evict_buf[pkg] = numa_alloc_interleaved_subset(g_evict_bytes, nm);
            numa_free_nodemask(nm);
        } else {
            g_evict_buf[pkg] = numa_alloc_onnode(g_evict_bytes, pkg_node);
        }
        if (!g_evict_buf[pkg]) { fprintf(stderr, "evict buf alloc failed\n"); goto out_ctx; }
        plat_cpu_pin(own_cpu);
        madvise(g_evict_buf[pkg], g_evict_bytes, MADV_HUGEPAGE);
        memset(g_evict_buf[pkg], 0x5A, g_evict_bytes);
        mlock(g_evict_buf[pkg], g_evict_bytes);
    }

    /* init the target/thrash lines FROM THE HOME CPU: touch (page-in) + flush,
     * so no remote/dir/HitMe state exists before an arm's own build runs. */
    plat_cpu_pin(g_home_cpu);
    if (lines) {
        madvise(lines, lines_bytes, MADV_NOHUGEPAGE);
        memset(lines, 0x77, lines_bytes); mlock(lines, lines_bytes);
        for (size_t o = 0; o < lines_bytes; o += LINE_SIZE) _mm_clflush(lines + o);
    }
    if (thr) {
        madvise(thr, thr_bytes, MADV_NOHUGEPAGE);
        memset(thr, 0x33, thr_bytes); mlock(thr, thr_bytes);
        for (size_t o = 0; o < thr_bytes; o += LINE_SIZE) _mm_clflush(thr + o);
    }
    _mm_mfence();

    int got_node = -1;
    if (lines)
        get_mempolicy(&got_node, NULL, 0, lines, MPOL_F_NODE | MPOL_F_ADDR);
    plat_report_say(g_rep, "[hitme_wc] home=S%d(node %d, got %d) home_cpu=%d req_cpu=%d(pkg%d)\n"
           "[hitme_wc] lines/round=%u rounds=%u passes=%d thrash_lines=%u evict_mb=%u\n",
           g_home_pkg, g_node, got_node, g_home_cpu, g_req_cpu, req_pkg,
           g_nlines, g_rounds,
           g_pmon_smoke ? SM_N_PASSES : (g_step1 ? S1_NUM_PASSES : NUM_PASSES),
           g_thrash_lines, g_evict_mb);
    g_out_dir = ctx->out_dir;

    if (g_hm_oracle) {
        rc = run_hitme_cand_oracle() ? 1 : 0;
        goto out_ctx;
    }
    if (g_hm_size) {
        rc = run_hitme_size(lines) ? 1 : 0;
        goto out_ctx;
    }
    if (g_hm_ways) {
        rc = run_hitme_ways() ? 1 : 0;
        goto out_ctx;
    }
    if (g_rm) {
        rc = run_hitme_remote_m() ? 1 : 0;
        goto out_ctx;
    }
    if (g_sx) {
        rc = run_hitme_setxways() ? 1 : 0;
        goto out_ctx;
    }
    if (g_ms) {
        rc = run_hitme_maskscan() ? 1 : 0;
        goto out_ctx;
    }
    if (g_sc) {
        rc = run_hitme_setcount() ? 1 : 0;
        goto out_ctx;
    }
    if (g_pmon_smoke) {
        rc = run_pmon_smoke(lines) ? 1 : 0;
        goto out_ctx;
    }

    if (g_step1) {
        const char *wn = g_step1_local ? "warm_l_fwd" : "warm_e_fwd";
        const char *cn = g_step1_local ? "cold_l_flush" : "cold_e_flush";
        const arm_t *warm = NULL, *cold = NULL;
        for (int a = 0; a < NUM_ARMS; a++) {
            if (!strcmp(ARMS[a].name, wn)) warm = &ARMS[a];
            if (!strcmp(ARMS[a].name, cn)) cold = &ARMS[a];
        }
        m2m_open_all();   /* home memory-path instruments (passes MA/MB) */
        imc_open_all();
        run_step1(warm, cold,
                  g_step1_local ? S1_LOCAL_SLOTS : S1_SLOTS,
                  g_step1_local ? S1_LOCAL_DESC  : S1_DESC,
                  g_step1_local ? "dir_lkup" : "hit",
                  lines, (unsigned)g_nlines, (unsigned)g_rounds);
        rc = 0;
        goto out_ctx;
    }

    ticks = malloc((size_t)g_nlines * g_rounds * sizeof(uint64_t));
    double rate_T[HB_MAX_ARMS][NUM_SLOTS]; memset(rate_T, 0, sizeof(rate_T));

    int run_idx = 0, thr_idx = 0;
    for (int a = 0; a < NUM_ARMS; a++) {
        if (!run[a]) continue;
        const arm_t *A = &ARMS[a];
        char *lbase = lines + (size_t)run_idx * NUM_PASSES * g_rounds * g_nlines * PAGE_SIZE;
        char *tbase = A->uses_thrash
                    ? thr + (size_t)thr_idx * NUM_PASSES * g_rounds * g_thrash_lines * LINE_SIZE : NULL;
        plat_report_say(g_rep, "\n==== arm %-14s %s\n     build: %s\n     expect: %s\n",
               A->name, A->timed_is_store ? "[timed req STORE]" : "[timed req LOAD]",
               A->desc, A->expect);
        const slot_t *pass_c = A->timed_is_store ? PASS_C_S_SLOTS : PASS_C_E_SLOTS;
        run_arm_pass(A, PASS_T, ANY_SLOTS, lbase, tbase, (unsigned)g_nlines,
                     (unsigned)g_rounds, (unsigned)g_thrash_lines,
                     ticks, rate_T[a]);
        run_arm_pass(A, PASS_C, pass_c,    lbase, tbase, (unsigned)g_nlines,
                     (unsigned)g_rounds, (unsigned)g_thrash_lines,
                     ticks, NULL);
        run_arm_pass(A, PASS_B, ANY_SLOTS, lbase, tbase, (unsigned)g_nlines,
                     (unsigned)g_rounds, (unsigned)g_thrash_lines,
                     ticks, NULL);
        run_idx++;
        if (A->uses_thrash) thr_idx++;
    }

    /* ---- verdict table (pass T home NET rates) ----
     * miss* is DERIVED (lookup - hit): HITME_MISS reads 0 on this SPR. */
    plat_report_say(g_rep, "\n==== step-0 verdicts (home NET pass-T rates per op; miss* = lookup - hit) ====\n");
    plat_report_say(g_rep, "%-16s %10s %10s %10s   verdict\n", "arm", "lookup", "hit", "miss*");
    for (int a = 0; a < NUM_ARMS; a++) {
        if (!run[a]) continue;
        double lk = rate_T[a][0], hit = rate_T[a][1], mis = lk - hit;
        /* hit is judged ABSOLUTE per op: lookup can inflate above 1/op with
         * PTE A/D-bit and ambient remainders, but a warm arm still means
         * "the timed op itself hit once" (~1.0/op). */
        const char *v = (hit >= 0.7)                  ? "WARM-HIT"
                      : (lk < 0.5)                    ? "NO-REMOTE (op resolved locally?)"
                      : (hit <= 0.2)                  ? "COLD-MISS"
                      :                                 "AMBIGUOUS";
        plat_report_say(g_rep, "%-16s %10.3f %10.3f %10.3f   %s\n", ARMS[a].name, lk, hit, mis, v);
    }
    plat_report_say(g_rep, "\ngate: a warm arm must read WARM-HIT, its cold partner COLD-MISS, and both\n"
           "      medians must sit at the first_touch (remote) level, before the step-1\n"
           "      TOR-residency cut is worth running.\n");

    rc = 0;

out_ctx:
    if (g_out_dir) hm_handoff_owner();  /* analyzer runs as the normal user */
    /* plat_cha_close() re-opens the shutter: a tool that exits with the global
     * freeze bit set zeroes every uncore counter on the box for every later
     * tool, including perf itself. */
    if (g_cha) { plat_cha_close(g_cha); g_cha = NULL; }
    free(ticks);
    if (lines) { munlock(lines, lines_bytes); numa_free(lines, lines_bytes); }
    if (thr)   { munlock(thr, thr_bytes); numa_free(thr, thr_bytes); }
    for (int pkg = 0; pkg < MAX_SOCKETS; pkg++)
        if (g_evict_buf[pkg]) {
            munlock(g_evict_buf[pkg], g_evict_bytes);
            numa_free(g_evict_buf[pkg], g_evict_bytes);
        }
    return exp_finish(ctx) || rc;
}
