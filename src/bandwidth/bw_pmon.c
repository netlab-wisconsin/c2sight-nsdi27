/**
 * File: src/bandwidth/bw_pmon.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   PMON evidence for the bandwidth harness — see include/bandwidth/bw_pmon.h.
 *
 *   Two instruments live here:
 *
 *   1. The CHA event GROUPS. Only 4 counters exist per CHA box, so the
 *      bandwidth-relevant events are split into groups and cha_mon_start_ex()
 *      programs one group per invocation; the sweeper reruns plateau points once
 *      per group. bw_pmon_map() then folds a WORK-minus-IDLE net snapshot into
 *      the named CSV slots, so the sweeper never needs to know the slot layout.
 *
 *   2. The iMC CAS counters. The SPR iMC PMON is an MMIO box with no PCICFG/MSR
 *      path, so the kernel perf driver has to do the mapping: open
 *      `uncore_imc_N/event=0x05,umask=<view>/` once per channel per socket via
 *      perf_event_open. Programming lifted from src/test/cacheline_state_latency.c
 *      (imc_perf_open_all) and src/sr_probe/hitme_warm_cold_probe.c.
 *
 *   ENCODING PROVENANCE — every constant below is either from include/pmon_msr.h
 *   or lifted verbatim from a validated probe in this repo; none are invented.
 *   The two landmines this project has already paid for:
 *     - SNOOP_RESP (0x5C) "snoop landed on a remote owner" needs umask 0x3C,
 *       NOT 0x1C: SPR answers SnpData-hits-M with Rsp*Fwd*WB (0x20) even on a
 *       2S box, and the documented Rsp*WB (0x10) path never fires. Runs before
 *       2026-07-24 undercounted every M-holder corner.
 *     - LLC_LOOKUP (0x34) counts NOTHING unless a request filter is ANDed into
 *       the extended umask. State bits live in umask[15:8], the request filter
 *       in ext[57:32].
 *
 *   Global-freeze gotcha: MSR 0x2ff0 gates the iMC perf counters too. A tool
 *   that exits with the freeze set makes every later CAS read return 0
 *   (`wrmsr -p 0/32 0x2ff0 0` clears it).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* the Makefile already passes -D_GNU_SOURCE */
#endif
#include <errno.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "bandwidth/bw_pmon.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_imc.h"

/* ------------------------------------------------------------------------- *
 * CHA event encodings not carried by include/pmon_msr.h
 * ------------------------------------------------------------------------- */

/* TOR_INSERTS/TOR_OCCUPANCY iA source queue + extended-umask placement.
 * pmon_msr.h gives TOR_XTRA_IA (0xC001FF, "all iA, hit+miss"); the MISS twin
 * has no constant there, so it is lifted verbatim from the two places that
 * already program it: src/cha_mon.c's default table (0x00c001fe00000000) and
 * src/test/cacheline_state_latency.c's TOR_XTRA_IA_MISS. */
#define BW_TOR_XTRA_IA_MISS   0xC001FEULL
#define BW_TOR_EXT(xtra)      (((uint64_t)(xtra)) << TOR_XTRA_SHIFT)

/* LLC_LOOKUP (0x34) state bits — authoritative encodings, lifted verbatim from
 * src/test/cacheline_state_latency.c (which cites uncore ref #639667 Table
 * 2-74). Note the S/E/M/F bit order is low->high, NOT the descending order an
 * earlier probe in this repo assumed.
 *   LLC:  I=0x01  S=0x10  E=0x20  M=0x40  F=0x80
 *   SF :  SF_S=0x02  SF_E=0x04  SF_H(HitMe)=0x08
 * The state field is a bit MASK, so ORing the states of one structure gives
 * "any lookup that found the line in that structure" — which is what a
 * bandwidth plateau wants (residency pressure, not the individual state).
 * Request AND State AND HOM are ANDed, so the ext filter is mandatory. */
#define BW_LLC_ST_ANY   0xF0   /* LLC  S|E|M|F : line resident in L3          */
#define BW_SF_ST_ANY    0x0E   /* SF   S|E|H   : line tracked in a private L2 */
#define BW_LLC_REQ_ANY_EXT  0x00001FE000000000ULL  /* any req / all srcs / both homes */

/* Single-state masks for the SOURCE group. The aggregate masks above answer
 * "is it tracked anywhere", which is not enough for the replan's witness rule:
 * a core forward and an LLC-direct service both look like a hit until SF and
 * LLC are separated, and clean-vs-dirty core residency is the E/M ambiguity
 * that decides whether a snoop is even required.
 *   SF_E 0x04  line in a core's private L2 in an E/M-like state
 *   SF_S 0x02  line in a core's private L2, Shared (the k-sharer corners)
 *   LLC_M 0x40 line dirty in L3 with no core copy (the CHA-direct source) */
#define BW_SF_ST_E      0x04
#define BW_SF_ST_S      0x02
#define BW_LLC_ST_M     0x40
/* The clean L3 states, for the host_llc / CLDEMOTE placement. F is dead on
 * this part (it folds into LLC_S), so S and E are the whole
 * clean-LLC picture. */
#define BW_LLC_ST_S     0x10
#define BW_LLC_ST_E     0x20

/* SNOOP_RESP (0x5C): the snoop landed on a remote owner.
 * RSPIFWD|RSPSFWD|RSPWB|RSPFWDWB. RSPFWDWB (0x20) is REQUIRED — see the
 * landmine note in the file header. Probed 2026-07-24 by
 * bin/snoop_resp_bin_probe (M arm fwdwb=0.99, wb=0.00; E arm sfwd=0.98). */
#define BW_UM_SNOOP_RESP_LAND  0x3C

/* OSB (0x55) opportunistic-snoop-broadcast, all sub-events. Same 0x1F the
 * validated probes use (src/hdm_probes/hdm_xsocket_snoop.c OSB_BCST_UMASK,
 * src/test/cacheline_state_latency.c UM_OSB_BCST). */
#define BW_UM_OSB_BCST         0x1F

/* ------------------------------------------------------------------------- *
 * The three groups
 * ------------------------------------------------------------------------- *
 * SLOT-0 CONSTRAINT: TOR_OCCUPANCY (0x36) is counter-0-only on SPR (Table
 * 2-76) — programmed into any other slot it silently reads 0. That is why the
 * "occ" group leads with occupancy instead of inserts. bw_pmon_map() knows the
 * layout, so slot order is invisible to the caller.
 */
const cha_mon_evt_t BW_PMON_GROUPS[BW_PMON_NGROUPS][CHA_MON_MAX_EVENTS] = {
    [BW_PMON_FLOW] = {
        { "TOR_INSERTS.IA",      CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_INSERTS.IA_MISS", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
          BW_TOR_EXT(BW_TOR_XTRA_IA_MISS) },
        { "SNOOPS_SENT.ALL",     CHA_EV_SNOOPS_SENT,
          SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
        { "DIR_LOOKUP.SNP",      CHA_EV_DIR_LOOKUP,  0x01, 0 },
    },
    [BW_PMON_OCC] = {
        { "TOR_OCCUPANCY.IA",    CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },                       /* ctr0-only event */
        { "TOR_INSERTS.IA",      CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "LLC_LOOKUP.SF_ANY",   CHA_EV_LLC_LOOKUP, BW_SF_ST_ANY,
          BW_LLC_REQ_ANY_EXT },
        { "LLC_LOOKUP.LLC_ANY",  CHA_EV_LLC_LOOKUP, BW_LLC_ST_ANY,
          BW_LLC_REQ_ANY_EXT },
    },
    [BW_PMON_SNOOP] = {
        { "SNOOP_RESP.LND",  CHA_EV_SNOOP_RESP,  BW_UM_SNOOP_RESP_LAND, 0 },
        { "SNOOPS_SENT.ALL", CHA_EV_SNOOPS_SENT,
          SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
        { "OSB.BCST",        CHA_EV_OSB,           BW_UM_OSB_BCST,      0 },
        { "HITME_LOOKUP.ANY",CHA_EV_HITME_LOOKUP,  UM_HITME_LOOKUP_ANY, 0 },
    },
    /* THE LOCATION WITNESS (replan §2-P1). A bandwidth number cannot say where
     * its data came from — core L2, LLC, or DRAM all look the same in GiB/s —
     * and three published incidents in this project were exactly that mistake.
     * This group answers it: llc_m ≈ 1/op says the LLC held it with no core
     * copy, everything near 0 with iMC CAS ≈ 1/op says DRAM, and
     * snoop_resp_lnd says whether a remote owner actually had to forward it.
     * iMC CAS is the fourth witness and rides --imc, which is why only three
     * location events are needed here.
     *
     * CAVEAT ON sf_e / sf_s — READ BEFORE CONCLUDING "A CORE HELD IT".
     * On socket 1 the CHA snoop filter registers the **CXL device** as a local
     * caching agent alongside the cores (+0.7–0.8 SF hit per
     * device-held line; device-S lands in sf_s, device-E/M in sf_e). The
     * request filter here is the any-request mask, so it does not exclude the
     * device either. An SF hit on this socket therefore means "some socket-1
     * SF agent held the line" — host core OR device — not "a host core".
     *
     * The discriminator is already collected: `nc` (RdCurr) never allocates in
     * the DCOH, so on an `-nc` row no SF entry can belong to the device and the
     * hit is unambiguously a core. Compare each corner's `-shared` row against
     * its own `-nc` twin before attributing SF hits to a host core. */
    [BW_PMON_SRC] = {
        { "LLC_LOOKUP.SF_E",  CHA_EV_LLC_LOOKUP, BW_SF_ST_E,  BW_LLC_REQ_ANY_EXT },
        { "LLC_LOOKUP.SF_S",  CHA_EV_LLC_LOOKUP, BW_SF_ST_S,  BW_LLC_REQ_ANY_EXT },
        { "LLC_LOOKUP.LLC_M", CHA_EV_LLC_LOOKUP, BW_LLC_ST_M, BW_LLC_REQ_ANY_EXT },
        { "SNOOP_RESP.LND",   CHA_EV_SNOOP_RESP, BW_UM_SNOOP_RESP_LAND, 0 },
    },
    /* THE CLEAN-SOURCE WITNESS (source-located-curves plan §6 H4).
     *
     * The `src` group above deliberately watches the DIRTY structures — SF_E,
     * SF_S, LLC_M — because those are what the targeted-pressure corners park
     * lines in. A CLDEMOTE-placed CLEAN LLC line hits none of them: llc_m is 0
     * because it is not dirty, sf_* is 0 because the core gave it up, and iMC
     * CAS is 0 because it never reaches DRAM. Every witness the `src` group can
     * see would read ~0, which is indistinguishable from "no counter fired at
     * all". This group closes that hole.
     *
     * SF_ANY (S|E|H) rides along as the FALSIFIER for the placement itself:
     * CLDEMOTE is architecturally a hint, so a part that ignores it leaves the
     * line in the core's L2 and this counter — not the bandwidth — is what says
     * so. A host_llc row with sf ~ 1 and llc ~ 0 is a core-source row wearing
     * an LLC-source name, and must be reported as a failed placement. */
    [BW_PMON_SRC_CLEAN] = {
        { "LLC_LOOKUP.LLC_S", CHA_EV_LLC_LOOKUP, BW_LLC_ST_S, BW_LLC_REQ_ANY_EXT },
        { "LLC_LOOKUP.LLC_E", CHA_EV_LLC_LOOKUP, BW_LLC_ST_E, BW_LLC_REQ_ANY_EXT },
        { "LLC_LOOKUP.SF_ANY",CHA_EV_LLC_LOOKUP, BW_SF_ST_ANY,BW_LLC_REQ_ANY_EXT },
        { "SNOOP_RESP.LND",   CHA_EV_SNOOP_RESP, BW_UM_SNOOP_RESP_LAND, 0 },
    },
    /* THE QUEUEING WITNESS (host_device_queueing plan §3.1). IA-vs-device TOR
     * residency pairs: TOR_OCCUPANCY.IA / TOR_INSERTS.IA is the host request
     * residency and the PRQ twin is the device's, so "does device full issue
     * inflate host TOR residency at matched bandwidth" has one group.
     *
     * ENCODING, measured 2026-08-14 (host_device_queueing sanity): device
     * CXL.cache traffic occupies TOR entries under TOR_UMASK_IO (occupancy
     * counts 232 cycles/op exactly) but TOR_INSERTS with TOR_UMASK_IO counts
     * NONE of it — 0x04 is "PRQ - IOSF, from a PCIe device" (uncore guide
     * Table 2-124) and the CXL.cache D2H path is the PRQ_NON_IOSF queue
     * (0x20, same table). Inserts therefore use TOR_UMASK_PRQ_NON_IOSF while
     * occupancy keeps 0x04 — verified: inserts then count the device ops 1:1.
     * TOR_OCCUPANCY.IA must stay slot 0 (ctr0-only event), same as the `occ`
     * group. */
    [BW_PMON_TORQ] = {
        { "TOR_OCCUPANCY.IA", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },                       /* ctr0-only event */
        { "TOR_INSERTS.IA",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_OCCUPANCY.IO", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IO,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.PRQ_NON_IOSF", CHA_EV_TOR_INSERTS, TOR_UMASK_PRQ_NON_IOSF,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    /* THE REMOTE-PATH WITNESS (plan §3.1 optional group).  RRQ is the HOME
     * CHA's queue for remote-socket reads (UPI -> home CHA), so its residency
     * pair localizes the cross-socket half of a remote-host-read stream;
     * IPQ (snoops received) and WBQ (remote write-backs) ride along as
     * activity witnesses.  Same encoding discipline as the main TORQ group:
     * TOR_OCCUPANCY in slot 0 only, TOR_XTRA_NOFILT for the non-IA queues. */
    /* THE WRITE-SIDE TWIN of `torq_remote` (work order 2026-09-02 E8).
     * A remote WRITE arrives at the home CHA on the WBQ, not the RRQ:
     * measured 2026-09-02, a far full-line NT store stream puts 1.003 WBQ
     * inserts per op at the home CHA and 0.000 on the near path.  Only ONE
     * TOR_OCCUPANCY fits a group (ctr0-only), so `torq_remote` can COUNT
     * those inserts and cannot TIME them; this group spends the occupancy
     * slot on WBQ instead and keeps RRQ and IPQ as inserts.
     * The WBQ umask is as undocumented on SPR as the RRQ one -- its inserts
     * half reconciles with the iMC write counter (1.00/op), which is the
     * evidence that it counts the right thing. */
    [BW_PMON_TORQ_WBQ] = {
        { "TOR_OCCUPANCY.WBQ", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_WBQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },                   /* ctr0-only event */
        { "TOR_INSERTS.WBQ",   CHA_EV_TOR_INSERTS,   TOR_UMASK_WBQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.RRQ",   CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.IPQ",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IPQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    [BW_PMON_TORQ_REMOTE] = {
        { "TOR_OCCUPANCY.RRQ", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },                   /* ctr0-only event */
        { "TOR_INSERTS.RRQ",   CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.IPQ",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IPQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.WBQ",   CHA_EV_TOR_INSERTS,   TOR_UMASK_WBQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    /* THE DEMAND-CLASS RESIDENCY PAIR (bw-lat decomposition, see bw_pmon.h).
     * Same slot discipline as `occ`: the occupancy/inserts residency pair
     * sits in slots 0/1 so every caller that reads "slot0 = occupancy-like,
     * slot1 = its inserts" keeps working; occupancy is ctr0-only.
     * IA_MISS_DRD is the canonical plat_msr.h value (0xC817FE), the same
     * filter the tor_residency_probe validated for the T_req work. */
    [BW_PMON_TOR_DRD] = {
        { "TOR_OCCUPANCY.IA_MISS_DRD", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_MISS_DRD) },              /* ctr0-only event */
        { "TOR_INSERTS.IA_MISS_DRD",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_MISS_DRD) },
        { "TOR_INSERTS.IA_DRD",        CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_DRD) },
        { "TOR_INSERTS.IA",            CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
    },
    /* THE WRITEBACK CLASS WINDOW (write self-load same-op, ds 2026-09-03
     * section 5.1).  Same slot discipline as `tor_drd`: the residency pair in
     * slots 0/1 with the ctr0-only occupancy first, denominators after.
     *
     * TOR_XTRA_IA_CLFLUSH is 0xC8C7FF = TOR_XTRA_IA | TOR_XTRA_OPC(0x118),
     * the IDI CLFlush opcode -- what a CLFLUSH of a dirty line inserts at the
     * requester CHA.  It keeps BOTH the hit and miss bits set, because a
     * writeback's "hit" is in the private cache and the LLC-lookup bits do
     * not describe it.
     *
     * Slot 2 (all iA) and slot 3 (the seed's RFO) are the two denominators
     * the ds's opcode-identity gate needs: `inserts / flushed line` in [0.9,
     * 1.1] says the pressure's flushes really land in the same class as the
     * probe's, and the RFO count beside it says the seed half is present. */
    [BW_PMON_TOR_CLFLUSH] = {
        { "TOR_OCCUPANCY.IA_CLFLUSH", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_CLFLUSH) },               /* ctr0-only event */
        { "TOR_INSERTS.IA_CLFLUSH",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_CLFLUSH) },
        { "TOR_INSERTS.IA",           CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_INSERTS.IA_MISS_RFO",  CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_MISS_RFO) },
    },
    /* THE SEED CLASS WINDOW (same ds).  An ordinary store to a line the core
     * does not own is an RFO read; the write self-load pays one per line
     * before it flushes that line back.  MISS_RFO rather than plain RFO
     * because the pressure stripe is 128 MiB per worker and every seed is
     * cold -- an RFO that hit would be a different (and much cheaper) event,
     * and pooling the two would dilute the window this group exists to time.
     * Slot 2 keeps hit+miss RFO so the miss FRACTION is checkable in the same
     * run, slot 3 the all-iA denominator. */
    [BW_PMON_TOR_RFO] = {
        { "TOR_OCCUPANCY.IA_MISS_RFO", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_MISS_RFO) },              /* ctr0-only event */
        { "TOR_INSERTS.IA_MISS_RFO",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_MISS_RFO) },
        { "TOR_INSERTS.IA_RFO",        CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_RFO) },
        { "TOR_INSERTS.IA",            CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
    },
    /* THE WRITEBACK-EVICT CLASS (diagnostic, see bw_pmon.h).  Same shape as
     * `tor_clflush` with the opcode swapped, and the CLFlush count kept in
     * slot 2 so the two classes are read out of one window rather than two
     * runs that a drifting machine could separate. */
    [BW_PMON_TOR_WBMTOI] = {
        { "TOR_OCCUPANCY.IA_WBMTOI", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_WBMTOI) },                /* ctr0-only event */
        { "TOR_INSERTS.IA_WBMTOI",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_WBMTOI) },
        { "TOR_INSERTS.IA_CLFLUSH",  CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_CLFLUSH) },
        { "TOR_INSERTS.IA",          CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
    },
    /* THE STREAMING-STORE CLASS WINDOW (host self-load threads ds
     * 2026-09-03 section 4.2).  The third member of the one-class-per-kernel
     * family: `tor_drd` times the rd kernel, `tor_clflush` the wb kernel, and
     * this one the nt kernel.  Without it the NT ladder had no class window at
     * all and its loaded residency had to be read off the all-iA `occ` pair,
     * which on a co-run window is the PRESSURE's average and not the probe's
     * request.
     *
     * TOR_XTRA_IA_WCILF is TOR_XTRA_IA | TOR_XTRA_OPC(0x10C) = 0xC867FF, the
     * IDI full-line streaming store (WCiLF) -- the request a pair of
     * _mm256_stream_si256 to one line produces once the write-combining buffer
     * evicts whole.  A PARTIAL WC eviction is a different opcode (WCiL) and is
     * deliberately not in this class: it would mean the kernel wrote half a
     * line and paid a read, which is the thing the gate is meant to catch.
     *
     * Slots 2/3 are tor_clflush's two denominators, for the same two gates:
     * all-iA is G-op's divisor, and MISS_RFO reads ~0 on a healthy NT stream
     * (ds section 6 item 10 -- an NT store must not read the line back). */
    [BW_PMON_TOR_WCILF] = {
        { "TOR_OCCUPANCY.IA_WCILF", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_WCILF) },                 /* ctr0-only event */
        { "TOR_INSERTS.IA_WCILF",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_WCILF) },
        { "TOR_INSERTS.IA",         CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_INSERTS.IA_MISS_RFO", CHA_EV_TOR_INSERTS,  TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_MISS_RFO) },
    },
    /* THE PROBE'S OWN TOR WINDOW (same ds, section 4.2 `tor_own`).
     *
     * Shape borrowed from pass 6 (BW_PMON_SFB_OWN_TOR) with ONE deliberate
     * change: all-iA instead of HIT_DRD.  Pass 6's probe was a pointer chase
     * and HIT_DRD was its class; this ladder runs three kernels -- a read, a
     * CLFLUSH and a streaming store -- and no single opcode class covers all
     * three, so the tid'd pair must be the aggregate.  The class split is what
     * the tor_drd / tor_clflush / tor_wcilf runs are for.
     *
     * SLOTS 2/3 ARE THE SAME PAIR UNFILTERED.  The FILTER0 tid applies to the
     * whole box, so a tid'd run cannot also carry an unfiltered count -- which
     * is exactly why they are here as INSERTS only twice over: slot 1 is the
     * probe's inserts, and a run whose slot 1 is not ~= its sample count did
     * not filter (G-own).  Slot 2 repeats the insert event so a mis-programmed
     * slot shows up as a disagreement between two counters that must be equal,
     * and slot 3 carries the DRd class so a read run can still see its own
     * opcode inside the tid'd window. */
    [BW_PMON_TOR_OWN] = {
        { "TOR_OCCUPANCY.IA(tid)", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },                       /* ctr0-only event */
        { "TOR_INSERTS.IA(tid)",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_INSERTS.IA(tid,2)", CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_INSERTS.IA_DRD(tid)", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_DRD) },
    },
    /* THE PROBE'S OWN INGRESS WINDOW (same ds; pass 38's shape).
     *
     * RxC_OCCUPANCY's IRQ umask is UNDOCUMENTED (plat_msr.h) and pass 38 is
     * where it was measured alive on this part.  It is kept here because
     * core_ns = p50 - own_ing_res - own_res needs the pre-TOR half from the
     * SAME requester as the TOR half, and the class-average `ingress` group
     * gives the window's mean over every tenant instead.
     *
     * Slots 2/3: the probe's own IRQ rejects (a bounce is time the request
     * spends without an ingress entry, so a large reject count means the
     * occupancy under-reports the wait), and its TOR inserts, which must equal
     * the tor_own run's slot 1 in the same cell -- two runs, one number, and
     * a disagreement means the tid moved between them. */
    [BW_PMON_IRQ_OWN] = {
        { "RxC_OCCUPANCY.IRQ?(tid)", CHA_EV_RxC_OCCUPANCY, UM_RXC_OCC_IRQ_UNDOC,
          0 },                               /* UNDOCUMENTED + ctr0-only event */
        { "RxC_INSERTS.IRQ(tid)",    CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ,     0 },
        { "RxC_INSERTS.IRQ_REJ(tid)",CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ_REJ, 0 },
        { "TOR_INSERTS.IA(tid)",     CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
    },
    /* THE PRE-TOR INGRESS PAIR (bw-lat decomposition, see bw_pmon.h).
     * RxC_OCCUPANCY (0x11) is ctr0-only like every occupancy event; the IRQ
     * umask is 0x01 on both events (perf JSON gives rxc_inserts.irq =
     * event 0x13 umask 0x1 and irq_rej = umask 0x2; the occupancy event's
     * queue bits follow the same assignment — its JSON lists IPQ=0x4,
     * RRQ=0x40, WBQ=0x80).  Cross-check at run time: on a solo cell the
     * IRQ inserts must land within a few % of TOR_INSERTS.IA (slot 3). */
    [BW_PMON_INGRESS] = {
        { "RxC_OCCUPANCY.IRQ",  CHA_EV_RxC_OCCUPANCY, 0x01, 0 },
                                                           /* ctr0-only event */
        { "RxC_INSERTS.IRQ",    CHA_EV_RxC_INSERTS,   0x01, 0 },
        { "RxC_INSERTS.IRQ_REJ",CHA_EV_RxC_INSERTS,   0x02, 0 },
        { "TOR_INSERTS.IA",     CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
    },
    /* THE DEVICE-SIDE INGRESS/RESIDENCY GROUP (device bw-lat decomposition,
     * see bw_pmon.h).
     *
     * WHAT IS DELIBERATELY ABSENT. This is the PRQ twin of `ingress`, but it
     * has no RxC_OCCUPANCY slot, because SPR has none for this queue: the
     * uncore guide's RxC_OCCUPANCY table (2-109) lists IPQ (0x04), RRQ (0x40)
     * and WBQ (0x80) and stops there — no IRQ, no PRQ. RxC_INSERTS (2-100)
     * does carry PRQ (0x10) and PRQ_REJ (0x20). So "how long does a device
     * request wait at the CHA door" is NOT measurable here, and the reject
     * COUNT is what is. That asymmetry is the finding, not an oversight, and
     * a reader who wants an ingress residency must be told it does not exist
     * rather than handed a number from the wrong queue.
     *
     * Slots 0/1 keep the usual residency-pair discipline (occupancy-like in
     * 0, its inserts in 1), so every caller that reads the pair positionally
     * keeps working. The pairing is the documented-asymmetric one the `torq`
     * group established and measured: occupancy under TOR_UMASK_IO, inserts
     * under TOR_UMASK_PRQ_NON_IOSF. (CORRECTED 2026-08-21: TOR_OCCUPANCY DOES
     * list a PRQ_NON_IOSF umask, Table 2-125 sheet 7 -- BW_PMON_PRQ_OCC below
     * programs it; the sentence that follows described the IO umask only.)
     * The IO occupancy umask is no PRQ_NON_IOSF umask
     * (Table 2-125), so this is the only pairing the hardware allows. */
    [BW_PMON_PRQ] = {
        { "TOR_OCCUPANCY.IO",  CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IO,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },                   /* ctr0-only event */
        { "TOR_INSERTS.PRQ_NON_IOSF", CHA_EV_TOR_INSERTS, TOR_UMASK_PRQ_NON_IOSF,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "RxC_INSERTS.PRQ",     CHA_EV_RxC_INSERTS, 0x10, 0 },
        { "RxC_INSERTS.PRQ_REJ", CHA_EV_RxC_INSERTS, 0x20, 0 },
    },
    /* THE CXL.mem-FILTERED RESIDENCY PAIR + ITS CONTROL (see bw_pmon.h).
     *
     * Slots 0/1 are the device TOR residency pair with the undocumented
     * CXL_MEM_ACC bit set; slots 2/3 are the SAME two inserts unfiltered and
     * IA-filtered. Read them together:
     *   slot1 / slot2  ~ 1 and slot3 ~ 0 on an HDM row      -> the bit selects
     *                                                          CXL-mem targets
     *   slot1 ~ 0 on a host-DRAM row                        -> confirms it
     *   slot1 ~ slot2 on BOTH rows                          -> the bit is inert
     *                                                          and slots 0/1
     *                                                          say nothing new
     * Occupancy is ctr0-only, so the filtered and unfiltered occupancies
     * cannot both be programmed; the inserts A/B is what decides the bit, and
     * the filtered occupancy is only worth reading once it has. */
    [BW_PMON_TORQ_CXL] = {
        { "TOR_OCCUPANCY.IO.CXL_MEM", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IO,
          BW_TOR_EXT(TOR_XTRA_CXL_MEM_ACC) },              /* ctr0-only event */
        { "TOR_INSERTS.PRQ_NON_IOSF.CXL_MEM", CHA_EV_TOR_INSERTS,
          TOR_UMASK_PRQ_NON_IOSF, BW_TOR_EXT(TOR_XTRA_CXL_MEM_ACC) },
        { "TOR_INSERTS.PRQ_NON_IOSF", CHA_EV_TOR_INSERTS, TOR_UMASK_PRQ_NON_IOSF,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.IA.CXL_MEM",   CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_CXL_MEM_ACC) },
    },
    /* Admission-split ds s12 (2026-08-21).  Two groups because occupancy is a
     * counter-0-only event and one group holds one of them.  Residency in ns
     * = slot0 / slot1 / 2.3 with the uncore pinned at 0x17. */
    [BW_PMON_PRQ_OCC] = {
        { "TOR_OCCUPANCY.PRQ_NON_IOSF", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_PRQ_NON_IOSF,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },                   /* ctr0-only event */
        { "TOR_INSERTS.PRQ_NON_IOSF", CHA_EV_TOR_INSERTS, TOR_UMASK_PRQ_NON_IOSF,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.ALL",     CHA_EV_TOR_INSERTS, TOR_UMASK_ALL,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "RxC_INSERTS.PRQ_REJ", CHA_EV_RxC_INSERTS, 0x20, 0 },
    },
    [BW_PMON_ALL_OCC] = {
        { "TOR_OCCUPANCY.ALL",   CHA_EV_TOR_OCCUPANCY, TOR_UMASK_ALL,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },                   /* ctr0-only event */
        { "TOR_INSERTS.ALL",     CHA_EV_TOR_INSERTS, TOR_UMASK_ALL,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.PRQ_NON_IOSF", CHA_EV_TOR_INSERTS, TOR_UMASK_PRQ_NON_IOSF,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.IA",      CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    /* ---- ldir_sf_busy (ds doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §5.2) ---
     *
     * TEN GROUPS FOR ONE EXPERIMENT, and the count is forced, not chosen.  The
     * question is "do the bystander reads that the snoop filter resolves have
     * to queue -- and when something IS rejected, was it the SF's fault or a
     * credit's".  Seven counters, four slots per box, so four passes over the
     * same cell, and three of those passes need a per-QUEUE flavour because
     * the queue-agnostic events are dead on this part (see pass 2).
     *
     * READ THE PASSES TOGETHER OR NOT AT ALL.  Pass 1 says how much traffic
     * the CHA took and how much of it bounced; pass 2 says how much of the
     * bouncing was structural; pass 3 says how much was credit.  A reject
     * total from pass 1 with no pass 2/3 beside it cannot answer the question
     * the experiment exists for, which is why the runner refuses to sweep
     * pass 1 alone.
     *
     * PASS 1, IRQ FLAVOUR: the probe is a core of this socket.  TOR_OCCUPANCY
     * is counter-0-only, so the residency pair leads (slots 0/1) exactly as in
     * every other group here, and the ingress counts follow.  occ/ins over the
     * window is the TOR residency in uncore cycles -- the POSTED cost that
     * sf_evict_ack proved the inserting core never waits for, and the reason
     * this group is a primary signal rather than a cross-check. */
    [BW_PMON_SFB_INGRESS_IRQ] = {
        { "TOR_OCCUPANCY.IA",     CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },                       /* ctr0-only event */
        { "TOR_INSERTS.IA",       CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "RxC_INSERTS.IRQ",      CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ,     0 },
        { "RxC_INSERTS.IRQ_REJ",  CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ_REJ, 0 },
    },
    /* PASS 1, PRQ FLAVOUR: the probe is the CXL device.
     *
     * TWO DEVIATIONS FROM ds §5.2's SENTENCE, both deliberate and both
     * measured.  The ds names TOR_OCCUPANCY.IO for the device residency; that
     * pairing was WITHDRAWN on 2026-08-21 (plat_msr.h, TOR_UMASK_PRQ_NON_IOSF)
     * when the two-occupancy-events-in-one-group aliasing behind it was found.
     * IO (0x04) is PRQ-IOSF, i.e. PCIe only, and reads ~0 for CXL.cache; the
     * umask that IS alive for both TOR_INSERTS and TOR_OCCUPANCY is
     * PRQ_NON_IOSF (0x20, Table 2-125 sheet 7).  Using the ds's literal
     * sentence would put a measured zero in the device rows' residency column
     * -- which reads exactly like "the device never queues".
     *
     * The second: there is NO RxC_OCCUPANCY.PRQ on this part (Table 2-109
     * lists IPQ/RRQ/WBQ only), so the device's ingress WAIT is not measurable
     * and this group does not pretend otherwise -- it carries the reject
     * COUNT, which is the decidable half. */
    [BW_PMON_SFB_INGRESS_PRQ] = {
        { "TOR_OCCUPANCY.PRQ_NON_IOSF", CHA_EV_TOR_OCCUPANCY,
          TOR_UMASK_PRQ_NON_IOSF, BW_TOR_EXT(TOR_XTRA_NOFILT) },
                                                           /* ctr0-only event */
        { "TOR_INSERTS.PRQ_NON_IOSF",   CHA_EV_TOR_INSERTS,
          TOR_UMASK_PRQ_NON_IOSF, BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "RxC_INSERTS.PRQ",      CHA_EV_RxC_INSERTS,   UM_RXC_INS_PRQ,     0 },
        { "RxC_INSERTS.PRQ_REJ",  CHA_EV_RxC_INSERTS,   UM_RXC_INS_PRQ_REJ, 0 },
    },
    /* PASS 1, RRQ FLAVOUR: the HOME side of a cross-socket probe (ds §5.1's
     * second hop).  This queue is the one the manual DOES give an occupancy
     * for, so slot 0 is RxC_OCCUPANCY.RRQ -- the pre-TOR wait itself, which
     * neither of the other two flavours can measure.
     *
     * Only ONE occupancy event fits a group, so the TOR residency is not in
     * this pass; the TOR INSERTS still are, under TOR_UMASK_RRQ.  The queue
     * umask is used rather than a locality ext filter on purpose: the
     * TOR_XTRA loc/rem field names are INVERTED against their values
     * (plat_msr.h's landmine note), and "which queue did it arrive on" is the
     * question anyway.
     *
     * The reject slot is RxC_RRQ1_REJECT (0x27) with every reason bit, because
     * RxC_INSERTS has no RRQ_REJ bit -- Table 2-100 pairs a _REJ only with IRQ
     * and PRQ. */
    [BW_PMON_SFB_INGRESS_RRQ] = {
        { "RxC_OCCUPANCY.RRQ",    CHA_EV_RxC_OCCUPANCY, UM_RXC_OCC_RRQ,     0 },
                                                           /* ctr0-only event */
        { "RxC_INSERTS.RRQ",      CHA_EV_RxC_INSERTS,   UM_RXC_INS_RRQ,     0 },
        { "RxC_RRQ1_REJECT.ANY",  CHA_EV_RxC_RRQ1_REJECT, UM_RXC_REJ1_ANY,  0 },
        { "TOR_INSERTS.RRQ",      CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    /* PASS 2 -- THE SF ATTRIBUTION, the only pass that can indict the snoop
     * filter, and THREE GROUPS because the queue-agnostic event is dead.
     *
     * ds §5.2 picks RxC_REQ_Q1_RETRY (0x2B) precisely because one event covers
     * IRQ+PRQ+IPQ+RRQ+WBQ ("everything except ISMQ", Table 2-115).  MEASURED
     * 2026-08-22 on a CHA taking 780,113,051 rejects in a 1.5 s window
     * (RxC_INSERTS.IRQ_REJ, the reference): RxC_REQ_Q1_RETRY.ANY = 0, while
     * RxC_IRQ1_REJECT.ANY = 753,021,878 of the same rejects.  The union event
     * does not count on this part.  So the reasons are read from the QUEUE the
     * probe's requests arrive on, the same three-way choice pass 1 makes.
     *
     * The reason bits are identical across the set-1 events (Tables 2-104,
     * 2-113, 2-117): SF_VICTIM = the request would have made an SF capacity
     * victim; LLC_OR_SF_WAY = a way conflict with another in-flight request;
     * PA_MATCH = an address conflict with one.  ANY0 rides along as the set-0
     * total, so "structural" and "credit" can be compared inside one pass
     * before pass 3 breaks the credit half down.
     *
     * The first live reading, same cell as above: SF_VICTIM 751,776,323,
     * LLC_OR_SF_WAY 0, PA_MATCH 791,852, ANY0 30 -- 99.9 % of the rejects
     * carry the SF-victim reason. */
    [BW_PMON_SFB_REASON_IRQ] = {
        { "IRQ1_REJECT.SF_VICTIM",     CHA_EV_RxC_IRQ1_REJECT,
          UM_RXC_REJ1_SF_VICTIM,     0 },
        { "IRQ1_REJECT.LLC_OR_SF_WAY", CHA_EV_RxC_IRQ1_REJECT,
          UM_RXC_REJ1_LLC_OR_SF_WAY, 0 },
        { "IRQ1_REJECT.PA_MATCH",      CHA_EV_RxC_IRQ1_REJECT,
          UM_RXC_REJ1_PA_MATCH,      0 },
        { "IRQ1_REJECT.ANY0",          CHA_EV_RxC_IRQ1_REJECT,
          UM_RXC_REJ1_ANY0,          0 },
    },
    [BW_PMON_SFB_REASON_PRQ] = {
        { "PRQ1_REJECT.SF_VICTIM",     CHA_EV_RxC_PRQ1_REJECT,
          UM_RXC_REJ1_SF_VICTIM,     0 },
        { "PRQ1_REJECT.LLC_OR_SF_WAY", CHA_EV_RxC_PRQ1_REJECT,
          UM_RXC_REJ1_LLC_OR_SF_WAY, 0 },
        { "PRQ1_REJECT.PA_MATCH",      CHA_EV_RxC_PRQ1_REJECT,
          UM_RXC_REJ1_PA_MATCH,      0 },
        { "PRQ1_REJECT.ANY0",          CHA_EV_RxC_PRQ1_REJECT,
          UM_RXC_REJ1_ANY0,          0 },
    },
    [BW_PMON_SFB_REASON_RRQ] = {
        { "RRQ1_REJECT.SF_VICTIM",     CHA_EV_RxC_RRQ1_REJECT,
          UM_RXC_REJ1_SF_VICTIM,     0 },
        { "RRQ1_REJECT.LLC_OR_SF_WAY", CHA_EV_RxC_RRQ1_REJECT,
          UM_RXC_REJ1_LLC_OR_SF_WAY, 0 },
        { "RRQ1_REJECT.PA_MATCH",      CHA_EV_RxC_RRQ1_REJECT,
          UM_RXC_REJ1_PA_MATCH,      0 },
        { "RRQ1_REJECT.ANY0",          CHA_EV_RxC_RRQ1_REJECT,
          UM_RXC_REJ1_ANY0,          0 },
    },
    /* PASS 3 -- THE CREDIT ATTRIBUTION, per queue for the same reason (the
     * set-0 union event RxC_REQ_Q0_RETRY is the twin of the dead 0x2B, and its
     * per-queue siblings carry the identical bit assignment: Table 2-103 for
     * IRQ0 is Table 2-114's list, bit for bit).
     *
     * AD_REQ_VN0 is "no credit to send the request onward", AK/IV_NON_UPI are
     * "cannot inject a ring message", and READ_NO_CREDITS is the CHA->iMC read
     * credit wall that a single CHA carrying a whole socket's DRAM traffic was
     * expected to hit first.
     *
     * IV_NON_UPI IS THE ONE CREDIT REASON THE SF CAUSES: a capacity victim's
     * back-invalidation IS an IV ring message.  So a run where IV_NON_UPI
     * rises with pass 4's SF_EVICTION rate is an SF cost showing up in the
     * credit column, and must not be filed under "credit, therefore not the
     * SF".  That is why it sits next to two reasons the SF cannot cause. */
    [BW_PMON_SFB_CREDIT_IRQ] = {
        { "IRQ0_REJECT.AD_REQ_VN0", CHA_EV_RxC_IRQ0_REJECT,
          UM_RXC_RETRY0_AD_REQ_VN0, 0 },
        { "IRQ0_REJECT.AK_NON_UPI", CHA_EV_RxC_IRQ0_REJECT,
          UM_RXC_RETRY0_AK_NON_UPI, 0 },
        { "IRQ0_REJECT.IV_NON_UPI", CHA_EV_RxC_IRQ0_REJECT,
          UM_RXC_RETRY0_IV_NON_UPI, 0 },
        { "READ_NO_CREDITS.ANY",    CHA_EV_READ_NO_CREDITS,
          UM_READ_NO_CREDITS_ANY,   0 },
    },
    [BW_PMON_SFB_CREDIT_PRQ] = {
        { "PRQ0_REJECT.AD_REQ_VN0", CHA_EV_RxC_PRQ0_REJECT,
          UM_RXC_RETRY0_AD_REQ_VN0, 0 },
        { "PRQ0_REJECT.AK_NON_UPI", CHA_EV_RxC_PRQ0_REJECT,
          UM_RXC_RETRY0_AK_NON_UPI, 0 },
        { "PRQ0_REJECT.IV_NON_UPI", CHA_EV_RxC_PRQ0_REJECT,
          UM_RXC_RETRY0_IV_NON_UPI, 0 },
        { "READ_NO_CREDITS.ANY",    CHA_EV_READ_NO_CREDITS,
          UM_READ_NO_CREDITS_ANY,   0 },
    },
    [BW_PMON_SFB_CREDIT_RRQ] = {
        { "RRQ0_REJECT.AD_REQ_VN0", CHA_EV_RxC_RRQ0_REJECT,
          UM_RXC_RETRY0_AD_REQ_VN0, 0 },
        { "RRQ0_REJECT.AK_NON_UPI", CHA_EV_RxC_RRQ0_REJECT,
          UM_RXC_RETRY0_AK_NON_UPI, 0 },
        { "RRQ0_REJECT.IV_NON_UPI", CHA_EV_RxC_RRQ0_REJECT,
          UM_RXC_RETRY0_IV_NON_UPI, 0 },
        { "READ_NO_CREDITS.ANY",    CHA_EV_READ_NO_CREDITS,
          UM_READ_NO_CREDITS_ANY,   0 },
    },
    /* PASS 4 -- THE PRESSURE'S SELF-WITNESS (gate G9).  A flat probe curve is
     * only a result if the pressure was doing what its name says, and each of
     * the six pressure kinds proves that here: `alloc` pressure must produce
     * SF_EVICTION (it inserts until the share is full), `fwd` pressure must
     * produce SNOOPS_SENT per insert (it hits an entry and snoops the holder),
     * and the xsock kinds must move the directory (DIR_LOOKUP / DIR_UPDATE).
     * Without this pass a pressure generator that silently did nothing would
     * produce the flattest, most convincing curve in the set. */
    [BW_PMON_SFB_SF_STATE] = {
        /* SF_EVICTION 0x3D IS THE LOCAL SNOOP FILTER ONLY, and it is blind to
         * the Remote SF (field guide, [rig]-tagged, lines 948/1172).  Every
         * `sf_evict_per_s` this experiment reports is therefore local-SF
         * evictions; an RS-home row's remote-SF back-invalidations are NOT in
         * it, and ds §7.5's slope figure must not be read as covering them. */
        { "SF_EVICTION.ANY",  CHA_EV_SF_EVICTION, UM_SF_EVICTION_ANY, 0 },
        /* THE `fwd` WITNESS IS THE SF HIT, NOT A SNOOP COUNT, and that is a
         * correction to ds §5.2 backed by measurement.
         *
         * The spec names SNOOPS_SENT.ALL here.  On this part that event does
         * not see an intra-socket SF-hit forward at all: in the ldir_bw_lat
         * runs (log/ldir_bw_lat/host_20260821_1818/ldir_intraC, `--cha-group
         * snoop`) the pair pool delivered 0 -> 33.4 GiB/s of forwards, about
         * 1.1 G of them in a window, while SNOOPS_SENT.ALL went DOWN, 6.46M ->
         * 5.67M, and tracked OSB.BCST to within 0.02 % at every rung -- it is
         * counting the home agent's broadcast snoops, which is ambient
         * cross-socket work, not this traffic.  A gate built on it could only
         * ever fail.
         *
         * LLC_LOOKUP with the SF state bits IS the event for "the lookup found
         * the line tracked in some core's private cache", which is the
         * definition of `fwd` pressure in ds §3.4.  The request filter in the
         * extended umask is mandatory -- LLC_LOOKUP counts nothing without it
         * (see the landmine note at the top of this file). */
        { "LLC_LOOKUP.SF_ANY", CHA_EV_LLC_LOOKUP, BW_SF_ST_ANY,
          BW_LLC_REQ_ANY_EXT },
        { "DIR_LOOKUP.ANY",   CHA_EV_DIR_LOOKUP,  UM_DIR_LOOKUP_ANY,  0 },
        { "DIR_UPDATE.ANY",   CHA_EV_DIR_UPDATE,  UM_DIR_UPDATE_ANY,  0 },
    },
    /* ======================================================================
     * v2.3 QUEUE CENSUS -- ds doc/specs/2026-08-25-ldir-sf-busy-update-ds.zh.md
     *
     * Every group below names its ds pass, the manual table its encodings came
     * from, and the hypothesis (U-number or D-number) it is there to decide.  A slot that
     * carries an UNDOCUMENTED encoding says so in place, because a zero from
     * one of those means "the umask is dead", not "the machine was quiet", and
     * the two are indistinguishable without the note.
     * ==================================================================== */

    /* PASS 6 (ds §5) -- THE PROBE'S OWN TOR RESIDENCY.  U1, and the first
     * thing Q-A needs: every residency this experiment has published so far
     * is a CLASS AVERAGE over every core hitting CHA X, and in a saturated
     * cell the sixteen pressure cores own ~99.9 % of the inserts, so the
     * probe's own wait is invisible in it.  FILTER0's tid is what separates
     * them (plat_msr.h), and the group is DRd-class because the probe is a
     * pointer chase: its hits are the forwards, its misses are not its own.
     * Slot 3 is the un-classed ingress count in the same window, which is what
     * lets U10 check that the filter actually filtered (a tid'd count should
     * be ~half the unfiltered one on a `diff` rung-0 cell, not equal to it). */
    [BW_PMON_SFB_OWN_TOR] = {
        { "TOR_OCCUPANCY.IA_HIT_DRD", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_HIT_DRD) },               /* ctr0-only event */
        { "TOR_INSERTS.IA_HIT_DRD",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_HIT_DRD) },
        { "TOR_INSERTS.IA_MISS_DRD",  CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_MISS_DRD) },
        { "RxC_INSERTS.IRQ",          CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ, 0 },
    },
    /* PASS 7 -- WAS THE PROBE ITSELF REJECTED, AND WHY (U7, Q-C).  v2 answered
     * "the CHA rejected 8 times per insert, 96 % SF_VICTIM" -- but that is the
     * pressure's own rejects, since the pressure IS the traffic.  Whether a
     * BYSTANDER pays any of it is a different question with a different
     * answer, and it is the one the curve is about.
     *
     * SF_VICTIM gets its own slot beside the STRUCT total on purpose: the
     * probe's lines are pinned and re-read, so they should never make a
     * capacity victim.  If the probe's rejects come back carrying SF_VICTIM,
     * the reason bit is about the PIPELINE PASS and not about the requester's
     * own line, which changes what the 96 % in v2 meant. */
    [BW_PMON_SFB_OWN_REJ] = {
        { "RxC_INSERTS.IRQ_REJ",       CHA_EV_RxC_INSERTS, UM_RXC_INS_IRQ_REJ, 0 },
        { "IRQ1_REJECT.STRUCT",        CHA_EV_RxC_IRQ1_REJECT,
          UM_RXC_REJ1_STRUCT,       0 },
        { "IRQ1_REJECT.SF_VICTIM",     CHA_EV_RxC_IRQ1_REJECT,
          UM_RXC_REJ1_SF_VICTIM,    0 },
        { "IRQ0_REJECT.ANY",           CHA_EV_RxC_IRQ0_REJECT,
          UM_RXC_RETRY0_ANY,        0 },
    },
    /* PASS 8 -- ONE PRESSURE CORE, same four figures as pass 1 but tid'd.
     * The control for pass 6: if the probe's residency rises and a pool core's
     * does not, the cost is not "the CHA got slower for everyone". */
    [BW_PMON_SFB_OWN_PRESS] = {
        { "TOR_OCCUPANCY.IA",     CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },                       /* ctr0-only event */
        { "TOR_INSERTS.IA",       CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "RxC_INSERTS.IRQ",      CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ,     0 },
        { "RxC_INSERTS.IRQ_REJ",  CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ_REJ, 0 },
    },
    /* PASS 9 -- THE ISMQ, the queue nothing in v2 counted (U3, Q-A).  p105:
     * ISMQ carries "when data is returned or when snoop responses come back
     * from the cores", i.e. the BACK HALF of a forward.  A `fwd x same` cell
     * whose extra time is in the forward's return leg shows up here and
     * nowhere else.
     *
     * THE TWO SETS ARE NOT SYMMETRIC HERE and that is a manual fact, not a
     * choice: the set-0 events (0x24 / 0x2C) carry the full eight credit
     * reasons, the set-1 events (0x25 / 0x2D) carry ONLY ANY0 and HA
     * (plat_msr.h).  Asking an ISMQ set-1 event for SF_VICTIM counts nothing.
     *
     * ds §10 item 27: ISMQ has no inserts and no occupancy event, so this pass
     * can say how OFTEN the return leg bounced and never how LONG it waited. */
    [BW_PMON_SFB_ISMQ] = {
        { "ISMQ0_REJECT.ANY",  CHA_EV_RxC_ISMQ0_REJECT, UM_RXC_RETRY0_ANY,  0 },
        { "ISMQ1_REJECT.ANY",  CHA_EV_RxC_ISMQ1_REJECT, UM_RXC_ISMQ1_ANY,   0 },
        { "ISMQ0_RETRY.ANY",   CHA_EV_RxC_ISMQ0_RETRY,  UM_RXC_RETRY0_ANY,  0 },
        { "ISMQ1_RETRY.ANY",   CHA_EV_RxC_ISMQ1_RETRY,  UM_RXC_ISMQ1_ANY,   0 },
    },
    /* PASS 10 -- THE RETRY QUEUE, and a re-test of a counter this repo already
     * called dead.  A *_REJECT is a transaction bouncing off a queue; an
     * OTHER*_RETRY is a transaction ALREADY IN a retry queue being rejected
     * again (p107-108, and the parenthetical matters: "sub-events encode the
     * reason for the NEXT reject").  So this is the DOSE -- how many times one
     * request goes round -- which is what D4 needs and what a reject rate
     * alone cannot give.
     *
     * Slots 2/3 re-run the 2026-08-22 finding that RxC_REQ_Q1_RETRY reads 0
     * against 780 M real rejects.  Both sets this time, in a window that also
     * holds a live OTHER*_RETRY, so "dead event" and "quiet window" can be
     * told apart and the conclusion can be written down instead of remembered. */
    [BW_PMON_SFB_RETRYQ] = {
        { "OTHER0_RETRY.ANY",   CHA_EV_RxC_OTHER0_RETRY, UM_RXC_RETRY0_ANY, 0 },
        { "OTHER1_RETRY.STRUCT",CHA_EV_RxC_OTHER1_RETRY, UM_RXC_REJ1_STRUCT,0 },
        { "REQ_Q0_RETRY.ANY",   CHA_EV_RxC_REQ_Q0_RETRY, UM_RXC_RETRY0_ANY, 0 },
        { "REQ_Q1_RETRY.ANY",   CHA_EV_RxC_REQ_Q1_RETRY, UM_RXC_REJ1_ANY,   0 },
    },
    /* PASS 11, IRQ FLAVOUR -- THE UNDOCUMENTED INGRESS OCCUPANCY (U2, Q-A).
     *
     * THE WHOLE GROUP IS AN A/B (ds §4.7), not a measurement, until it passes.
     * Slot 0's umask is not in Table 2-109; slot 2's EVENT CODE is not in the
     * SPR event list at all.  Both are inferred (plat_msr.h says from what),
     * and the null hypothesis for both is "reads zero".  The pass is arranged
     * so the A/B is decidable inside one cell: slot 1 is the DOCUMENTED insert
     * count for the same queue, so occ/ins has a denominator that is certainly
     * real, and slot 3's clock gives the window.  A rung-0 `diff` cell should
     * show a small positive cycles-per-insert if the umask lives; anything
     * else and both slots are dead and Q-A falls back to U1's inference. */
    [BW_PMON_SFB_RXC_OCC_IRQ] = {
        { "RxC_OCCUPANCY.IRQ?",   CHA_EV_RxC_OCCUPANCY, UM_RXC_OCC_IRQ_UNDOC, 0 },
                                             /* UNDOCUMENTED + ctr0-only event */
        { "RxC_INSERTS.IRQ",      CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ,     0 },
        /* SLOT 2 WAS THE RxC_EXT_STARVED GUESS (event 0x12) UNTIL 2026-08-25.
         * It is gone because the A/B ds §4.7 asked for came back with the
         * worst possible answer: 0x12/0x01 returns the UNCORE CLOCK, bit for
         * bit equal to slot 3 in both cells that ran it (plat_msr.h carries
         * the readings).  Divided by the insert count it would have reported
         * a permanently blocked ingress arbiter.
         *
         * What replaces it is the counter that closes the one question still
         * open about slot 0.  RxC_OCCUPANCY.IRQ is alive -- it has been alive
         * since the bw-lat decomposition -- but whether its window INCLUDES
         * the wait after a request is bounced off the queue is unverified
         * (doc/writing/plots/path2_bw_lat_curve/caption.md keeps that as the
         * soft step in its "other" remainder).  With the bounce count in the
         * same window, occupancy per insert and occupancy per bounce are both
         * readable, and the two together are what decides it. */
        { "RxC_INSERTS.IRQ_REJ",  CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ_REJ, 0 },
        { "CLOCKTICKS",           CHA_EV_CLOCKTICKS,    0,                  0 },
    },
    /* PASS 11, PRQ FLAVOUR -- the same A/B for the device's ingress queue, on
     * the rows where the device is the traffic (ds §6.1 B4).  It drops the
     * RxC_EXT_STARVED slot: that guess is anchored to an IRQ-only derived
     * metric and there is no PRQ reading of it to infer, so the slot carries
     * the documented PRQ reject count instead of a second blind code. */
    [BW_PMON_SFB_RXC_OCC_PRQ] = {
        { "RxC_OCCUPANCY.PRQ?",   CHA_EV_RxC_OCCUPANCY, UM_RXC_OCC_PRQ_UNDOC, 0 },
                                             /* UNDOCUMENTED + ctr0-only event */
        { "RxC_INSERTS.PRQ",      CHA_EV_RxC_INSERTS,   UM_RXC_INS_PRQ,     0 },
        { "RxC_INSERTS.PRQ_REJ",  CHA_EV_RxC_INSERTS,   UM_RXC_INS_PRQ_REJ, 0 },
        { "CLOCKTICKS",           CHA_EV_CLOCKTICKS,    0,                  0 },
    },
    /* PASS 12 -- THE CLASS AVERAGE, SPLIT BY CLASS.  Pass 6 gets the probe's
     * own residency; this one keeps the class average but stops mixing the
     * forwards (hits), the cold-read pool's DRAM reads (misses) and the
     * holders' re-writes (RFO) into one number.  Where pass 6's tid is not
     * available -- a device probe row has no core to filter -- this is the
     * closest thing left. */
    [BW_PMON_SFB_TOR_CLASS] = {
        { "TOR_OCCUPANCY.IA_HIT_DRD", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_HIT_DRD) },               /* ctr0-only event */
        { "TOR_INSERTS.IA_HIT_DRD",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_HIT_DRD) },
        { "TOR_INSERTS.IA_MISS_DRD",  CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_MISS_DRD) },
        { "TOR_INSERTS.IA_RFO",       CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_RFO) },
    },
    /* PASS 13 -- THE VICTIM'S OWN TOR ENTRY.  TOR_UMASK_EVICT is "TOR
     * allocation occurred as a result of SF/LLC evictions (came from the
     * ISMQ)", so slot 0 over slot 1 is the residency of an EVICTION, directly.
     * sf_evict_ack measured that the inserting core pays 0 ns for it while the
     * CHA's own TOR stays busy ~300 ns; that number came from a class-average
     * difference, and this pair replaces the inference with a reading.
     * Slots 2/3 are the two victim counts beside it -- the snoop filter's and
     * the LLC's -- so "how many" and "how long" share one window. */
    [BW_PMON_SFB_TOR_EVICT] = {
        { "TOR_OCCUPANCY.EVICT", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_EVICT, 0 },
                                                           /* ctr0-only event */
        { "TOR_INSERTS.EVICT",   CHA_EV_TOR_INSERTS,   TOR_UMASK_EVICT, 0 },
        { "SF_EVICTION.ANY",     CHA_EV_SF_EVICTION,   UM_SF_EVICTION_ANY, 0 },
        /* LLC_VICTIMS.ALL is umask 0x0F *with xtra 0* -- a stale nonzero
         * extended umask silently turns it into LOCAL_ALL or REMOTE_ALL. */
        { "LLC_VICTIMS.ALL",     CHA_EV_LLC_VICTIMS,   UM_LLC_VICTIMS_ALL, 0 },
    },
    /* PASS 14 -- THE REMOTE-REQUEST RESIDENCY, formalised (ds §11 item 12).
     * This is the group Q-D's every reading hangs on: on the cross-socket rows
     * only the device's reads arrive on the RRQ (the holder cores are local
     * and the pool goes through IRQ), so the class average IS the device's.
     *
     * SLOT 0 IS AN UNDOCUMENTED UMASK.  Table 2-125 gives TOR_OCCUPANCY no
     * RRQ row at all -- sheet 7 stops at PRQ_NON_IOSF.  It counts anyway: the
     * isolated build of run C read a residency increment on it that tracked
     * the probe's own delta one for one.  Same standing as PRQ_NON_IOSF, and
     * the same obligation: every cell self-checks with slot 1 over the device
     * op rate (~1), and prose says "undocumented umask, validated by". */
    [BW_PMON_SFB_TORQ_REMOTE2] = {
        { "TOR_OCCUPANCY.RRQ",   CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },  /* UNDOCUMENTED umask, ctr0-only ev */
        { "TOR_INSERTS.RRQ",     CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.IPQ",     CHA_EV_TOR_INSERTS,   TOR_UMASK_IPQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.WBQ",     CHA_EV_TOR_INSERTS,   TOR_UMASK_WBQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    /* PASS 15 -- THE FORWARD LEG'S SHAPE.  How many snoops CHA X sent and what
     * came back.  RSPCNFLCT shares a slot with RSPWB because it is the
     * candidate for the widening IQR on `alloc x same`: a snoop that lands on
     * a core with the same line still in flight.
     *
     * CAVEAT THAT DECIDES HOW THIS IS READ (ds §9 item 8): under `same` the
     * SF's back-invalidations are ALSO snoops, ~4e7/s of them, answered RspI.
     * So the data-less responses drown; only the data-carrying ones
     * (RSPIFWD / RSPSFWD / RSPWB / RSPFWDWB) can be normalised per probe op,
     * which is why RSPI and RSPS are not in this group at all. */
    [BW_PMON_SFB_SNOOP2] = {
        { "SNOOPS_SENT.LOCAL",        CHA_EV_SNOOPS_SENT, UM_SNOOPS_SENT_LOCAL, 0 },
        { "SNOOPS_SENT.DIRECT_LOCAL", CHA_EV_SNOOPS_SENT,
          UM_SNOOPS_SENT_DIRECT_LOCAL, 0 },
        { "SNOOP_RESP_LOCAL.FWD",     CHA_EV_SNOOP_RESP_LOCAL,
          UM_SNOOP_RESP_FWD_ANY, 0 },
        { "SNOOP_RESP_LOCAL.WB_CNFLCT", CHA_EV_SNOOP_RESP_LOCAL,
          (UM_SNOOP_RESP_RSPWB | UM_SNOOP_RESP_RSPCNFLCT), 0 },
    },
    /* PASS 16 -- THE SNOOP FILTER'S OWN SLOW PATH, plus one negative control.
     * MISC2.RMW_LATE_SF_INSERT is the manual's "Late Snoop Filter Allocation";
     * if `alloc x same`'s cost is the SF taking a slow allocation path rather
     * than the queue in front of it, this is where it appears.
     * Slot 3 is the CONTROL and it must read ZERO: this host has no PMM, so a
     * nonzero PMM_QOS throttle would mean the machine is throttling for a
     * reason outside the experiment, and the cell is void rather than
     * interesting. */
    [BW_PMON_SFB_HA_MISC] = {
        { "MISC2.RMW_LATE_SF_INSERT", CHA_EV_MISC2, UM_MISC2_RMW_LATE_SF_INSERT, 0 },
        { "MISC2.RMW_SF_LATE_CV",     CHA_EV_MISC2, UM_MISC2_RMW_SF_LATE_CV,     0 },
        { "DIRECT_GO.HA_TOR_DEALLOC", CHA_EV_DIRECT_GO, UM_DIRECT_GO_HA_TOR_DEALLOC, 0 },
        { "PMM_QOS.IRQ_ANY",          CHA_EV_PMM_QOS, UM_PMM_QOS_IRQ_ANY,        0 },
    },
    /* ---- PASSES 17-28 and 35: THE CMS CENSUS ----------------------------
     * All twelve are programmed in the CHA box but describe that box's MESH
     * STOP, so they are read for EVERY CHA, not just X and Y
     * (bw_pmon_sfb_is_census).  Their counter restriction is UNPUBLISHED, so
     * every occupancy-class event sits in slot 0 and never shares a group with
     * a second one -- pass 35 is the A/B that would lift the rule.
     *
     * WHAT THEY CANNOT SAY (ds §10 item 25): there is no map from a CHA id to
     * a tile coordinate and none from a core to a tile, so these answer "does
     * this socket bounce / throttle, and on which CHA ids" and NEVER "on the
     * hops between the probe and CHA X". */

    /* PASS 17 -- requests waiting at the mesh stop, before the CHA door.  The
     * first counter Q-B has ever had for "the time is outside CHA X". */
    [BW_PMON_SFB_CMS_RX_AD] = {
        { "RxR_OCCUPANCY.AD_ALL",   CMS_EV_RxR_OCCUPANCY,   UM_CMS_AD_ALL, 0 },
                                              /* occupancy class -> slot 0 */
        { "RxR_INSERTS.AD_ALL",     CMS_EV_RxR_INSERTS,     UM_CMS_AD_ALL, 0 },
        { "RxR_CRD_STARVED.AD_ALL", CMS_EV_RxR_CRD_STARVED, UM_CMS_AD_ALL, 0 },
        { "RxR_BUSY_STARVED.AD_ALL",CMS_EV_RxR_BUSY_STARVED,UM_CMS_AD_ALL, 0 },
    },
    /* PASS 18 -- the same for the data ring.  A probe's read is one AD request
     * out and one BL line back, so the two rings answer different halves. */
    [BW_PMON_SFB_CMS_RX_BL] = {
        /* 0x24, NOT 0x44 (changed 2026-08-26, block P6).  Table 2-34 p59 gives
         * RxR_OCCUPANCY's BL_CRD as 0x20 while still printing BL_ALL as 0x44,
         * which is self-contradictory: 0x44 there is BL_UNCRD plus a bit the
         * table never defines, so it misses credited BL.  0x24 is the same two
         * rows built from their own unambiguous entries.  The INSERTS twin in
         * slot 1 keeps 0x44 because Table 2-33 p58 is self-consistent. */
        { "RxR_OCCUPANCY.BL_ALL",   CMS_EV_RxR_OCCUPANCY,   UM_CMS_RXR_OCC_BL_ALL, 0 },
                                              /* occupancy class -> slot 0 */
        { "RxR_INSERTS.BL_ALL",     CMS_EV_RxR_INSERTS,     UM_CMS_BL_ALL, 0 },
        { "RxR_CRD_STARVED.BL_ALL", CMS_EV_RxR_CRD_STARVED, UM_CMS_BL_ALL, 0 },
        { "RxR_BYPASS.AD_ALL",      CMS_EV_RxR_BYPASS,      UM_CMS_AD_ALL, 0 },
    },
    /* PASS 19 -- the snoop leg (IV) and the response leg (AK).
     * DEVIATION FROM ds §5, taken deliberately: the ds puts RxR_OCCUPANCY.AK
     * in slot 2 and offers RxR_INSERTS.AK as the fallback "if the ctr0
     * restriction holds".  It is taken, because the restriction is unknown for
     * CMS and two occupancy events in one group have already produced a wrong
     * number in this repo once (the TORQ withdrawal).  Pass 35 is what would
     * let this go back to two occupancies. */
    [BW_PMON_SFB_CMS_RX_IVAK] = {
        { "RxR_OCCUPANCY.IV",     CMS_EV_RxR_OCCUPANCY,   UM_CMS_IV, 0 },
                                              /* occupancy class -> slot 0 */
        { "RxR_INSERTS.IV",       CMS_EV_RxR_INSERTS,     UM_CMS_IV, 0 },
        { "RxR_INSERTS.AK",       CMS_EV_RxR_INSERTS,     UM_CMS_AK, 0 },
        { "RxR_CRD_STARVED.IV",   CMS_EV_RxR_CRD_STARVED, UM_CMS_IV, 0 },
    },
    /* PASS 20 -- the horizontal egress: "the queue at CHA Y's door", the
     * direct counter for the mesh-backpressure half of U6.
     * SLOT 3 USES A DIFFERENT UMASK ON PURPOSE.  TxR_HORZ_STARVED (0xA5,
     * Table 2-50 p68) re-uses the low bits: AD_ALL is 0x01 there, not 0x11.
     * Programming the family umask on it would select two unrelated bits. */
    [BW_PMON_SFB_CMS_TX_H] = {
        { "TxR_HORZ_OCCUPANCY.AD_ALL",  CMS_EV_TxR_HORZ_OCCUPANCY,   UM_CMS_AD_ALL, 0 },
                                              /* occupancy class -> slot 0 */
        { "TxR_HORZ_INSERTS.AD_ALL",    CMS_EV_TxR_HORZ_INSERTS,     UM_CMS_AD_ALL, 0 },
        { "TxR_HORZ_CYCLES_FULL.AD_ALL",CMS_EV_TxR_HORZ_CYCLES_FULL, UM_CMS_AD_ALL, 0 },
        { "TxR_HORZ_STARVED.AD_ALL",    CMS_EV_TxR_HORZ_STARVED,
          UM_CMS_STARVED_AD_ALL, 0 },              /* 0x01 here, NOT 0x11 */
    },
    /* PASS 21 -- the vertical egress.  The *0 event carries AD/AK/BL/IV for
     * both agents; the *1 twin carries only AKC, so an AKC figure cannot share
     * a counter program with this one.
     *
     * BOTH AGENTS, CHANGED 2026-08-26 (egress ds §3.1).  Until v2.4 all four
     * slots programmed AD_AG0 alone.  A CMS stop has two agents and the guide
     * publishes NO map from a core to one of them, so if a core injects on
     * agent 1 this pass reads zero for the very tile it was aimed at -- and a
     * zero here reads as "the core's egress is not where the time goes",
     * which is the conclusion the pass exists to test.  0x11 is AD_AG0 |
     * AD_AG1 and is valid on all four events (plat_msr.h, four tables cited);
     * pass 37 splits the agents so the merge is documented, not blind. */
    [BW_PMON_SFB_CMS_TX_V] = {
        { "TxR_VERT_OCCUPANCY0.AD_ALL",  CMS_EV_TxR_VERT_OCCUPANCY0,  UM_CMS_VERT_AD_ALL, 0 },
                                              /* occupancy class -> slot 0 */
        { "TxR_VERT_INSERTS0.AD_ALL",    CMS_EV_TxR_VERT_INSERTS0,    UM_CMS_VERT_AD_ALL, 0 },
        { "TxR_VERT_CYCLES_FULL0.AD_ALL",CMS_EV_TxR_VERT_CYCLES_FULL0,UM_CMS_VERT_AD_ALL, 0 },
        { "TxR_VERT_STARVED0.AD_ALL",    CMS_EV_TxR_VERT_STARVED0,    UM_CMS_VERT_AD_ALL, 0 },
    },
    /* PASS 22 -- the data egress.  Same deviation as pass 19: the ds's second
     * occupancy (TxR_VERT_OCCUPANCY0.BL_AG0) is replaced by its inserts twin,
     * which the ds itself names as the fallback.
     *
     * BOTH AGENTS ON THE VERTICAL SLOTS, CHANGED 2026-08-26 -- the same defect
     * pass 21 carried and for the same reason.  These two slots programmed
     * BL_AG0 alone, so if the agent that returns data to a given tile is agent
     * 1 they read a flat zero, and a zero on a data-return counter reads as
     * "the data leg is not the wait".  0x44 is BL_AG0 | BL_AG1 in the *0 bit
     * layout (plat_msr.h, UM_CMS_VERT_BL_ALL). */
    [BW_PMON_SFB_CMS_TX_BL] = {
        { "TxR_HORZ_OCCUPANCY.BL_ALL",   CMS_EV_TxR_HORZ_OCCUPANCY,   UM_CMS_BL_ALL, 0 },
                                              /* occupancy class -> slot 0 */
        { "TxR_HORZ_CYCLES_FULL.BL_ALL", CMS_EV_TxR_HORZ_CYCLES_FULL, UM_CMS_BL_ALL, 0 },
        { "TxR_VERT_INSERTS0.BL_ALL",    CMS_EV_TxR_VERT_INSERTS0,    UM_CMS_VERT_BL_ALL, 0 },
        { "TxR_VERT_CYCLES_FULL0.BL_ALL",CMS_EV_TxR_VERT_CYCLES_FULL0,UM_CMS_VERT_BL_ALL, 0 },
    },
    /* PASS 23 -- "IS THE MESH FULL", the direct test of the phrase the results
     * index has been carrying as a hypothesis with no counter behind it.  A
     * bounce is a message that reached its stop and could not be taken in, so
     * it goes round again.  Sink-starvation is the same wall seen from the
     * other side.
     * Only the low four bits are used because the four events are NOT
     * symmetric: the VERT bounce adds AKC at 0x10 and the HORZ sink-starved
     * adds AK_AG1 at 0x20, with bit 4 undefined there. */
    [BW_PMON_SFB_CMS_BOUNCE] = {
        { "RING_BOUNCES_HORZ.AD_BL",      CMS_EV_RING_BOUNCES_HORZ,      UM_CMS_BOUNCE_AD_BL, 0 },
        { "RING_BOUNCES_VERT.AD_BL",      CMS_EV_RING_BOUNCES_VERT,      UM_CMS_BOUNCE_AD_BL, 0 },
        { "RING_SINK_STARVED_HORZ.AD_BL", CMS_EV_RING_SINK_STARVED_HORZ, UM_CMS_BOUNCE_AD_BL, 0 },
        { "RING_SINK_STARVED_VERT.AD_BL", CMS_EV_RING_SINK_STARVED_VERT, UM_CMS_BOUNCE_AD_BL, 0 },
    },
    /* PASS 24 -- ring utilisation for the request and data classes.  These
     * count packets PASSING THROUGH the tile as well as ones it sources or
     * sinks, so they are a load figure and never a latency (ds §10 item 28).
     * They exist to tell "the ring near Y is busy" from "the ring near Y is
     * blocking", which pass 23 answers. */
    [BW_PMON_SFB_CMS_INUSE] = {
        { "HORZ_RING_AD_IN_USE.ALL", CMS_EV_HORZ_RING_AD_IN_USE, UM_CMS_RING_ALL, 0 },
        { "HORZ_RING_BL_IN_USE.ALL", CMS_EV_HORZ_RING_BL_IN_USE, UM_CMS_RING_ALL, 0 },
        { "VERT_RING_AD_IN_USE.ALL", CMS_EV_VERT_RING_AD_IN_USE, UM_CMS_RING_ALL, 0 },
        { "VERT_RING_BL_IN_USE.ALL", CMS_EV_VERT_RING_BL_IN_USE, UM_CMS_RING_ALL, 0 },
    },
    /* PASS 25 -- the two rings a FORWARD uses: IV carries the snoop out to the
     * holder core, AK carries its response back (U4).
     * THE IV RING TAKES 0x05, NOT 0x0F.  Table 2-70 p78: "There is only 1 IV
     * ring.  Therefore, if one wants to monitor the 'Even' ring, they should
     * select both UP_EVEN and DN_EVEN."  0x0F would count the one ring twice. */
    [BW_PMON_SFB_CMS_INUSE_IVAK] = {
        { "HORZ_RING_IV_IN_USE.ALL", CMS_EV_HORZ_RING_IV_IN_USE, UM_CMS_RING_IV_ALL, 0 },
        { "VERT_RING_IV_IN_USE.ALL", CMS_EV_VERT_RING_IV_IN_USE, UM_CMS_RING_IV_ALL, 0 },
        { "HORZ_RING_AK_IN_USE.ALL", CMS_EV_HORZ_RING_AK_IN_USE, UM_CMS_RING_ALL,    0 },
        { "VERT_RING_AK_IN_USE.ALL", CMS_EV_VERT_RING_AK_IN_USE, UM_CMS_RING_ALL,    0 },
    },
    /* PASS 26 -- THE ACTIVE THROTTLE (U5), the other candidate mechanism for
     * Q-B and the one that fits its shape best.  p50 for the VERT umask: "If
     * IRQ egress is full, then agents will throttle outgoing AD IDI
     * transactions."  A CHA whose ingress is full making OTHER agents send
     * less is a different thing from a congested mesh, and it explains without
     * strain why the cost tracks the number of cores rather than the bytes,
     * why UPI- and CXL-sourced traffic does not pay it, and why CHA X's own
     * counters stay clean.
     *
     * IT IS NOT PROOF ON ITS OWN.  "Agents" is undefined in the guide (ds §10
     * item 30), so the verdict comes from the controls: the signal must appear
     * on X and the other CHAs as well as on Y, and it must VANISH in the N = 4
     * cell that offers the same bandwidth from a quarter as many cores.
     * Slot 2's event has no umask table and an empty definition; 0x00 is the
     * first of the two values ds §4.5 tries, and a zero here is recorded as
     * "try 0x01 next run", not as an answer. */
    [BW_PMON_SFB_CMS_DISTRESS] = {
        { "DISTRESS_ASSERTED.VERT", CMS_EV_DISTRESS_ASSERTED, UM_CMS_DISTRESS_VERT, 0 },
        { "DISTRESS_ASSERTED.HORZ", CMS_EV_DISTRESS_ASSERTED, UM_CMS_DISTRESS_HORZ, 0 },
        { "RING_SRC_THRTL.try0",    CMS_EV_RING_SRC_THRTL,    UM_CMS_SRC_THRTL_TRY0, 0 },
        { "CMS_CLOCKTICKS",         CMS_EV_CMS_CLOCKTICKS,    0,                    0 },
    },
    /* PASS 27 -- transgress credits: the third way a mesh stop can hold a
     * message, after "queue full" (pass 20) and "sink will not take it"
     * (pass 23).
     * SLOT 3'S EVENT CODE IS 0xD4, NOT 0xD2.  The 0xD0-0xD7 block interleaves
     * STALL0/STALL1 in the low bit and puts AD/BL in bit 2, so BL_AG0's STALL0
     * event is 0xD4; the ds's reading of the block as eight STALL0 events
     * would have put a STALL0/AD_AG1 counter under a BL label (plat_msr.h).
     * Both stall slots are STALL0, i.e. transgress 0-7; transgress 8-15 needs
     * the STALL1 twins and two more counters. */
    [BW_PMON_SFB_CMS_CRD] = {
        { "AG0_AD_CRD_OCCUPANCY0.ALL", CMS_EV_AG0_AD_CRD_OCCUPANCY0, UM_CMS_TGR_ALL, 0 },
                                              /* occupancy class -> slot 0 */
        { "AG0_AD_CRD_ACQUIRED0.ALL",  CMS_EV_AG0_AD_CRD_ACQUIRED0,  UM_CMS_TGR_ALL, 0 },
        { "STALL0_NO_TxR_HORZ_CRD_AD_AG0.ALL", CMS_EV_STALL0_NO_TxR_HORZ_CRD_AD_AG0,
          UM_CMS_TGR_ALL, 0 },
        { "STALL0_NO_TxR_HORZ_CRD_BL_AG0.ALL", CMS_EV_STALL0_NO_TxR_HORZ_CRD_BL_AG0,
          UM_CMS_TGR_ALL, 0 },
    },
    /* PASS 28 -- the census's tail: ordering stalls on the snoop ring, egress
     * NACKs on both directions, and the machine-check-adjacent MISC_EXTERNAL
     * pair.  Nothing here is a primary judge; it is here so that "we looked at
     * every mesh counter" is a true sentence. */
    [BW_PMON_SFB_CMS_ORDER] = {
        { "EGRESS_ORDERING.IV",     CMS_EV_EGRESS_ORDERING, UM_CMS_EGR_ORD_IV_ANY, 0 },
        { "TxR_HORZ_NACK.AD_ALL",   CMS_EV_TxR_HORZ_NACK,   UM_CMS_AD_ALL,         0 },
        { "TxR_VERT_NACK0.AD_AG0",  CMS_EV_TxR_VERT_NACK0,  UM_CMS_VERT_AD_AG0,    0 },
        { "MISC_EXTERNAL.MBE",      CMS_EV_MISC_EXTERNAL,   UM_CMS_MISC_EXT_MBE_ANY, 0 },
    },
    /* ---- PASSES 29-34: Q-D, THE HOME SIDE OF A DEVICE-INITIATED READ -----
     * All six are HOME-ONLY (bw_pmon_sfb_is_home_only).  The opcode filter
     * matches RRQ entries and NOT PRQ entries, and on counter 3 it fakes a hit
     * (project_tor_inserts_prq_non_iosf), so a requester-side run would return
     * a plausible wrong number.  Hence also the rule that counter 3 is ALWAYS
     * the unfiltered denominator in the three opcode passes -- pinned by the
     * unit test, not by care.
     *
     * Slot 0 of all six is the SAME residency, TOR_OCCUPANCY.RRQ, so whatever
     * a pass discriminates is measured in the same window as the wait it is
     * trying to explain.  That umask is undocumented-but-measured; see
     * pass 14. */

    /* PASS 29 -- is the device's read RdCur?  p348 calls RdCur the opcode
     * "typically issued by I/O proxy entities", which is a reason to LOOK, not
     * a reason to assume (ds §10 item 38).  Slot 2 carries RdData in the same
     * window so the two candidates are counted against one denominator. */
    [BW_PMON_SFB_RRQ_OPC_CUR] = {
        { "TOR_OCCUPANCY.RRQ[RdCur]", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_RRQ_RDCUR) },        /* ctr0-only, undoc umask */
        { "TOR_INSERTS.RRQ[RdCur]",   CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_RRQ_RDCUR) },
        { "TOR_INSERTS.RRQ[RdData]",  CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_RRQ_RDDATA) },
        { "TOR_INSERTS.RRQ",          CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },       /* ctr3 = the DENOMINATOR only */
    },
    /* PASS 30 -- the same question aimed at RdData, which is what a CORE's
     * read of a remote line arrives as.  If both device hints land on RdCur
     * and the core control lands on RdData, the two requesters are running
     * different home-side flows and D1 has its answer. */
    [BW_PMON_SFB_RRQ_OPC_DATA] = {
        { "TOR_OCCUPANCY.RRQ[RdData]",   CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_RRQ_RDDATA) },      /* ctr0-only, undoc umask */
        { "TOR_INSERTS.RRQ[RdDataMig]",  CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_RRQ_RDDATAMIG) },
        { "TOR_INSERTS.RRQ[RdCode]",     CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_RRQ_RDCODE) },
        { "TOR_INSERTS.RRQ",             CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },       /* ctr3 = the DENOMINATOR only */
    },
    /* PASS 31 -- closes the opcode set with RdDataMig and InvOwn, and re-reads
     * RdCur in slot 2.  That re-read is the cross-WINDOW check on pass 29's
     * slot 1: the two are different cells, so agreement means the opcode
     * attribution is a property of the traffic and not of one window. */
    [BW_PMON_SFB_RRQ_OPC_MIG] = {
        { "TOR_OCCUPANCY.RRQ[RdDataMig]", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_RRQ_RDDATAMIG) },   /* ctr0-only, undoc umask */
        { "TOR_INSERTS.RRQ[InvOwn]",      CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_RRQ_INVOWN) },
        { "TOR_INSERTS.RRQ[RdCur]",       CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_RRQ_RDCUR) },
        { "TOR_INSERTS.RRQ",              CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },       /* ctr3 = the DENOMINATOR only */
    },
    /* PASS 32 -- DOES THE HOME FORWARD, OR WRITE BACK AND THEN COMPLETE (D2).
     * The holder is an S0 core holding the line M; the device reads it from
     * across the link.  If the home forwards, the response is RspIFwd/RspSFwd
     * and no memory write happens; if it writes back first, the response
     * carries WB and pass 33 sees an iMC write per op.
     *
     * WHICH EVENT COUNTS IT IS ITSELF UNDECIDED, so both are programmed:
     * SNOOP_RESP (0x5C) and SNOOP_RESP_LOCAL (0x5D) have bit-for-bit identical
     * umasks and the guide's only stated difference is that 0x5D says "to
     * local CA requests".  Rung 0 decides between them by arithmetic: ~1e6
     * device reads a second, all hitting the holder's M line, so whichever
     * event carries ~1 per op is the one that sees this traffic.
     * The umasks are the DATA-CARRYING responses only, because under `same`
     * the SF's back-invalidations answer RspI ~4e7 times a second and would
     * bury a per-op figure (ds §9 item 8). */
    [BW_PMON_SFB_HOME_SERVE] = {
        { "TOR_OCCUPANCY.RRQ",          CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },          /* ctr0-only, undoc umask */
        { "SNOOP_RESP.WB",              CHA_EV_SNOOP_RESP,       UM_SNOOP_RESP_WB_ANY,  0 },
        { "SNOOP_RESP_LOCAL.WB",        CHA_EV_SNOOP_RESP_LOCAL, UM_SNOOP_RESP_WB_ANY,  0 },
        { "SNOOP_RESP_LOCAL.FWD",       CHA_EV_SNOOP_RESP_LOCAL, UM_SNOOP_RESP_FWD_ANY, 0 },
    },
    /* PASS 33 -- THE WRITEBACK LEG ITSELF (D2).  Slot 1 counts the writes the
     * CHA actually issued into the memory controller, per device op; slot 2
     * says whether that leg had to wait for a credit as the storm builds.
     * CAVEAT ON SLOT 1: IMC_WRITES_COUNT.FULL is full-line NON-ISOCH writes
     * only -- partial and ISOCH writes are separate umask bits -- so it is the
     * right counter for a 64 B dirty-line writeback and the wrong one for
     * "all writes into the iMC". */
    [BW_PMON_SFB_HOME_WB] = {
        { "TOR_OCCUPANCY.RRQ",       CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },          /* ctr0-only, undoc umask */
        { "IMC_WRITES_COUNT.FULL",   CHA_EV_IMC_WRITES_COUNT, UM_IMC_WRITES_FULL,      0 },
        { "WRITE_NO_CREDITS.ANY",    CHA_EV_WRITE_NO_CREDITS, UM_WRITE_NO_CREDITS_ANY, 0 },
        { "SNOOPS_SENT.REMOTE",      CHA_EV_SNOOPS_SENT,      UM_SNOOPS_SENT_REMOTE,   0 },
    },
    /* PASS 34 -- FAST GO OR SLOW GO (D5).  A direct-to-core completion is the
     * short path home; a requester that cannot receive one takes the long way.
     * A device proxied through a CHA is not a core, so this is a STRUCTURAL
     * difference between the two requesters rather than a load effect -- and
     * the core control (ds §6.1 C5) is what turns that from a story into a
     * comparison.
     * TWO WARNINGS TRAVEL WITH THIS GROUP.  The manual gives these umasks NO
     * descriptions at all (plat_msr.h), so the reading of the symbol names is
     * an inference and prose must label it one.  And a count says which path
     * was taken, never how long it took: the time stays in slot 0
     * (ds §10 item 37). */
    [BW_PMON_SFB_HOME_GO] = {
        { "TOR_OCCUPANCY.RRQ",             CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },          /* ctr0-only, undoc umask */
        { "DIRECT_GO.HA_SUPPRESS_NO_D2C",  CHA_EV_DIRECT_GO,     UM_DIRECT_GO_HA_SUPPRESS_NO_D2C, 0 },
        { "DIRECT_GO_OPC.FAST",            CHA_EV_DIRECT_GO_OPC, UM_DIRECT_GO_OPC_FAST_ANY,       0 },
        { "DIRECT_GO_OPC.SLOW",            CHA_EV_DIRECT_GO_OPC, UM_DIRECT_GO_OPC_SLOW_ANY,       0 },
    },
    /* PASS 35 -- THE CMS SLOT A/B (ds §4.7 row 3).  Can a CMS occupancy event
     * count outside counter 0?  The guide leaves the Ctrs column blank for
     * every CMS event, so the whole census currently pays a slot for a rule
     * nobody has tested.
     *
     * WHY IT IS NOT "THE SAME EVENT IN TWO SLOTS".  That is the obvious A/B
     * and it is the wrong one: if the failure mode is ALIASING onto counter 0
     * -- which is what bit this repo before -- the two slots read EQUAL and
     * the test concludes "no restriction" exactly when the restriction is
     * real.  So each occupancy sits beside its own inserts twin here, and the
     * verdict comes from comparing THIS group's slots 1 and 3 with pass 17's
     * slot 0 and pass 20's slot 0 in the SAME cell: agreement means the
     * occupancy counts wherever it is put. */
    [BW_PMON_SFB_CMS_SLOT_AB] = {
        { "RxR_INSERTS.AD_ALL",        CMS_EV_RxR_INSERTS,        UM_CMS_AD_ALL, 0 },
        { "RxR_OCCUPANCY.AD_ALL@1",    CMS_EV_RxR_OCCUPANCY,      UM_CMS_AD_ALL, 0 },
        { "TxR_HORZ_INSERTS.AD_ALL",   CMS_EV_TxR_HORZ_INSERTS,   UM_CMS_AD_ALL, 0 },
        { "TxR_HORZ_OCCUPANCY.AD_ALL@3", CMS_EV_TxR_HORZ_OCCUPANCY, UM_CMS_AD_ALL, 0 },
    },

    /* ---- PASSES 36-37: v2.4, THE EGRESS PATCH ---------------------------
     * (ds doc/specs/2026-08-26-ldir-sf-busy-egress-ds.zh.md §3.2, §3.1) */

    /* PASS 36 -- HOW HOME SERVED THE READ.  The census established WHERE the
     * device's microseconds are spent -- inside home CHA X's RRQ TOR entry,
     * after allocation -- and then had to infer WHAT the entry was waiting
     * for, because every counter it had read zero:
     *   - pass 15 counts only the DATA-CARRYING snoop responses (RspIFwd /
     *     RspSFwd / RspWb), on purpose: under `same` the snoop filter's own
     *     back-invalidations answer RspI tens of millions of times a second
     *     and would bury a per-op figure.  So "the holder answered with no
     *     data" and "home never snooped at all" both looked like zero.  Slot
     *     0 counts RSPI|RSPS and tells them apart -- at rung 0, where the
     *     back-invalidation storm is not running, that reading is clean.
     *   - "the read went to memory" was an inference from the absence of a
     *     forward.  Slot 1 counts it.
     *   - slots 2 and 3 split the directory write by PIPELINE.  HA is the
     *     memory path (the write rides the home pipeline, on the critical
     *     path); TOR is the remote-hit / cache-to-cache path (after the
     *     forward).  Which one carries the device's read is a structural
     *     difference from a core's read, not a load effect.
     *
     * SELF-CHECK, IN THE SAME CELL (ds §5): slots 2 + 3 must add up to pass
     * 4's DIR_UPDATE.ANY, and slot 0 plus pass 15's response slots must come
     * out near pass 15's SNOOPS_SENT.LOCAL.  Both are umask checks first and
     * readings second.
     *
     * NOT home-only.  Nothing here carries a TOR opcode filter, so unlike
     * passes 29-34 it is legal on the requester hop too -- it just answers a
     * different CHA's question there. */
    [BW_PMON_SFB_HOME_PATH] = {
        { "SNOOP_RESP_LOCAL.RSPI_RSPS", CHA_EV_SNOOP_RESP_LOCAL,
          (UM_SNOOP_RESP_RSPI | UM_SNOOP_RESP_RSPS), 0 },
        { "IMC_READS_COUNT.NORMAL",     CHA_EV_IMC_READS_COUNT, UM_IMC_READS_NORMAL, 0 },
        { "DIR_UPDATE.HA",              CHA_EV_DIR_UPDATE,      UM_DIR_UPDATE_HA,    0 },
        { "DIR_UPDATE.TOR",             CHA_EV_DIR_UPDATE,      UM_DIR_UPDATE_TOR,   0 },
    },
    /* PASS 37 -- WHICH VERTICAL AGENT.  A census pass, and the only one whose
     * job is to name a wire rather than measure a queue: it puts the same two
     * events on agent 0 and agent 1 side by side so "the core injects on
     * agent N" is a reading with a number under it.
     *
     * NO OCCUPANCY EVENT HERE, deliberately.  The slot-0 policy would allow
     * exactly one, and one agent's occupancy without the other's is the same
     * half-blindness pass 21 just stopped paying for.  Inserts and
     * cycles-full are ordinary counters and fit four to a group.
     *
     * IT IS ONLY WORTH RUNNING ONCE per placement -- the ds runs it in the
     * P1 tile scan and nowhere else, because the agent a given tile's core
     * uses does not depend on the rung. */
    [BW_PMON_SFB_CMS_TX_V_AG] = {
        { "TxR_VERT_INSERTS0.AD_AG0",     CMS_EV_TxR_VERT_INSERTS0,
          UM_CMS_VERT_AD_AG0, 0 },
        { "TxR_VERT_INSERTS0.AD_AG1",     CMS_EV_TxR_VERT_INSERTS0,
          UM_CMS_VERT_AD_AG1, 0 },
        { "TxR_VERT_CYCLES_FULL0.AD_AG0", CMS_EV_TxR_VERT_CYCLES_FULL0,
          UM_CMS_VERT_AD_AG0, 0 },
        { "TxR_VERT_CYCLES_FULL0.AD_AG1", CMS_EV_TxR_VERT_CYCLES_FULL0,
          UM_CMS_VERT_AD_AG1, 0 },
    },

    /* PASS 38 -- THE PROBE'S OWN WAIT IN CHA X's IRQ (egress ds §13.2).
     * Slot 0 is pass 11's occupancy (the umask the guide does not list but
     * which is measured alive on this part -- plat_msr.h), slot 1 its
     * inserts twin, both under FILTER0 = the probe core.  Slot 2 is the
     * probe's own bounce count in the same window (pass 7's slot 0, so the
     * two runs check each other), slot 3 is pass 6's insert count for the
     * same reason.  A tid'd slot 1 that is not ~1/p50 means the filter did
     * not take and the pass is void (ds §13.5 U10'). */
    [BW_PMON_SFB_OWN_IRQ_OCC] = {
        { "RxC_OCCUPANCY.IRQ?",     CHA_EV_RxC_OCCUPANCY, UM_RXC_OCC_IRQ_UNDOC, 0 },
                                             /* UNDOCUMENTED + ctr0-only event */
        { "RxC_INSERTS.IRQ",        CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ,     0 },
        { "RxC_INSERTS.IRQ_REJ",    CHA_EV_RxC_INSERTS,   UM_RXC_INS_IRQ_REJ, 0 },
        { "TOR_INSERTS.IA_HIT_DRD", CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_HIT_DRD) },
    },

    /* ---- v2.5 ATTRIBUTION, passes 39-42 (attribution ds §3.2) ----------
     * Slot 0 of every one of these is the SAME TOR_OCCUPANCY.RRQ the whole
     * question is about, so each pass explains a residency it measured
     * itself rather than one from another window.
     *
     * PASS 39 -- WHAT THE HOLDER ANSWERED.  RspFwd (0x80) is, per Table
     * 2-123, "only possible for RdCur when a snoop HITM/E in a remote
     * caching agent and it directly forwards data to a requestor without
     * changing the requestor's cacheline state" -- exactly the device's `nc`
     * read.  It has never been programmed on this machine.  RspCnflct says
     * whether the two transactions per op collide.  RspI is split out of
     * pass 36's RSPI|RSPS pair so the `nc` / `c` difference is readable. */
    [BW_PMON_SFB_RESP_A] = {
        { "TOR_OCCUPANCY.RRQ",         CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },          /* ctr0-only, undoc umask */
        { "SNOOP_RESP_LOCAL.RSPFWD",   CHA_EV_SNOOP_RESP_LOCAL,
          UM_SNOOP_RESP_RSPFWD, 0 },
        { "SNOOP_RESP_LOCAL.RSPCNFLCT", CHA_EV_SNOOP_RESP_LOCAL,
          UM_SNOOP_RESP_RSPCNFLCT, 0 },
        { "SNOOP_RESP_LOCAL.RSPI",     CHA_EV_SNOOP_RESP_LOCAL,
          UM_SNOOP_RESP_RSPI, 0 },
    },

    /* PASS 40 -- RspS ALONE, and WHICH KIND of snoop the LOCAL count was.
     * SNOOPS_SENT.LOCAL is a total; BCST_LOCAL says it was a broadcast (an
     * OSB, which pass 41 confirms from the other side) and DIRECT_REMOTE
     * says whether the device's own request class ever sends a directed
     * snoop -- pass 15 already read DIRECT_LOCAL as 0. */
    [BW_PMON_SFB_RESP_B] = {
        { "TOR_OCCUPANCY.RRQ",          CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },          /* ctr0-only, undoc umask */
        { "SNOOP_RESP_LOCAL.RSPS",      CHA_EV_SNOOP_RESP_LOCAL,
          UM_SNOOP_RESP_RSPS, 0 },
        { "SNOOPS_SENT.BCST_LOCAL",     CHA_EV_SNOOPS_SENT,
          UM_SNOOPS_SENT_BCST_LOCAL, 0 },
        { "SNOOPS_SENT.DIRECT_REMOTE",  CHA_EV_SNOOPS_SENT,
          UM_SNOOPS_SENT_DIRECT_REMOTE, 0 },
    },

    /* PASS 41 -- WAS IT AN OSB BROADCAST, AND FOR WHOSE REQUEST.  The event
     * counts BY REQUEST (Table 2-93), so LOCAL ~ 1/op means the holder's RFO
     * caused it and REMOTE ~ 0 means the device's read did not.  That is the
     * attribution question read from the snoop-sending side. */
    [BW_PMON_SFB_OSB] = {
        { "TOR_OCCUPANCY.RRQ",       CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },          /* ctr0-only, undoc umask */
        { "OSB.LOCAL",               CHA_EV_OSB, UM_OSB_LOCAL,              0 },
        { "OSB.REMOTE",              CHA_EV_OSB, UM_OSB_REMOTE,             0 },
        { "OSB.RFO_HITS_SNP_BCAST",  CHA_EV_OSB, UM_OSB_RFO_HITS_SNP_BCAST, 0 },
    },

    /* PASS 42 -- THE HITME RULE, WITNESSED.  A HitMe entry is allocated only
     * when a forward served a REMOTE request, so the core line should HIT and
     * skip the directory lookup while the device line should LOOK UP and MISS.
     * HITME_MISS is a dead counter on this part and is deliberately absent. */
    [BW_PMON_SFB_HITME] = {
        { "TOR_OCCUPANCY.RRQ",   CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },          /* ctr0-only, undoc umask */
        { "HITME_LOOKUP.ANY",    CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
        { "HITME_HIT.ANY",       CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },
        { "DIR_LOOKUP.SNP",      CHA_EV_DIR_LOOKUP,   UM_DIR_LOOKUP_SNP,   0 },
    },

    /* ==== v2.5 QUEUE CENSUS, tier 1 (qcensus plan section 4.1) =============
     * One queue per group.  Slot 0 is that queue's occupancy (a ctr0-only
     * event), slot 1 its insert twin -- occ/ins is the reading -- and slots
     * 2/3 the two reject sets' ANY.  ANY is 0xFF, the OR of all eight reason
     * bits, so a zero there proves every bit is zero; that is what lets tier 2
     * skip a queue without losing anything (plan G-Q5).
     *
     * EVERY TOR SLOT CARRIES BW_TOR_EXT(TOR_XTRA_NOFILT), and that is not
     * decoration.  Without the extension the TOR filter is not opened and the
     * counter reads a flat ZERO -- which in a census table is indistinguishable
     * from "this queue takes no TOR entries".  The 2026-08-26 Q-A/Q-B campaign
     * ran with it missing on the PRQ / IPQ / WBQ / IRQ_NON_IA / IRQ_IA / EVICT
     * slots and read 0 on all of them while the PRQ INGRESS was carrying
     * 2.47 M inserts/s in the same cell.  test_q_passes() now refuses a TOR
     * slot with a zero extension. */
    [BW_PMON_SFB_Q_IRQ] = {
        { "RxC_OCCUPANCY.IRQ?",          CHA_EV_RxC_OCCUPANCY,    UM_RXC_OCC_IRQ_UNDOC,    0 },  /* undocumented, measured alive */
        { "RxC_INSERTS.IRQ",             CHA_EV_RxC_INSERTS,      UM_RXC_INS_IRQ,          0 },
        { "IRQ0_REJECT.ANY",             CHA_EV_RxC_IRQ0_REJECT,  UM_RXC_RETRY0_ANY,       0 },
        { "IRQ1_REJECT.ANY",             CHA_EV_RxC_IRQ1_REJECT,  UM_RXC_REJ1_ANY,         0 },
    },
    [BW_PMON_SFB_Q_IRQ_TOR] = {
        { "TOR_OCCUPANCY.IA",            CHA_EV_TOR_OCCUPANCY,    TOR_UMASK_IA,            BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_INSERTS.IA",              CHA_EV_TOR_INSERTS,      TOR_UMASK_IA,            BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_INSERTS.IRQ_NON_IA",      CHA_EV_TOR_INSERTS,      TOR_UMASK_IRQ_NON_IA,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },  /* is the device HERE?  plan E4 (b) */
        { "RxC_INSERTS.IRQ_REJ",         CHA_EV_RxC_INSERTS,      UM_RXC_INS_IRQ_REJ,      0 },
    },
    [BW_PMON_SFB_Q_PRQ] = {
        { "RxC_OCCUPANCY.PRQ?",          CHA_EV_RxC_OCCUPANCY,    UM_RXC_OCC_PRQ_UNDOC,    0 },  /* undocumented; Task 0 measured it ALIVE */
        { "RxC_INSERTS.PRQ",             CHA_EV_RxC_INSERTS,      UM_RXC_INS_PRQ,          0 },
        { "PRQ0_REJECT.ANY",             CHA_EV_RxC_PRQ0_REJECT,  UM_RXC_RETRY0_ANY,       0 },
        { "PRQ1_REJECT.ANY",             CHA_EV_RxC_PRQ1_REJECT,  UM_RXC_REJ1_ANY,         0 },
    },
    [BW_PMON_SFB_Q_PRQ_TOR] = {
        { "TOR_OCCUPANCY.PRQ_NON_IOSF",  CHA_EV_TOR_OCCUPANCY,    TOR_UMASK_PRQ_NON_IOSF,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.PRQ_NON_IOSF",    CHA_EV_TOR_INSERTS,      TOR_UMASK_PRQ_NON_IOSF,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.PRQ_IOSF",        CHA_EV_TOR_INSERTS,      TOR_UMASK_IO,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },  /* the PCIe share */
        { "RxC_INSERTS.PRQ_REJ",         CHA_EV_RxC_INSERTS,      UM_RXC_INS_PRQ_REJ,      0 },
    },
    [BW_PMON_SFB_Q_IPQ] = {
        { "RxC_OCCUPANCY.IPQ",           CHA_EV_RxC_OCCUPANCY,    UM_RXC_OCC_IPQ,          0 },
        { "RxC_INSERTS.IPQ",             CHA_EV_RxC_INSERTS,      UM_RXC_INS_IPQ,          0 },
        { "IPQ0_REJECT.ANY",             CHA_EV_RxC_IPQ0_REJECT,  UM_RXC_RETRY0_ANY,       0 },
        { "IPQ1_REJECT.ANY",             CHA_EV_RxC_IPQ1_REJECT,  UM_RXC_REJ1_ANY,         0 },
    },
    [BW_PMON_SFB_Q_IPQ_TOR] = {
        { "TOR_OCCUPANCY.IPQ",           CHA_EV_TOR_OCCUPANCY,    TOR_UMASK_IPQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.IPQ",             CHA_EV_TOR_INSERTS,      TOR_UMASK_IPQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.ALL",             CHA_EV_TOR_INSERTS,      TOR_UMASK_ALL,           BW_TOR_EXT(TOR_XTRA_NOFILT) },  /* the closure denominator */
        { "CLOCKTICKS",                  CHA_EV_CLOCKTICKS,       0,                       0 },  /* plan G-Q2: the window self-check */
    },
    [BW_PMON_SFB_Q_RRQ] = {
        { "RxC_OCCUPANCY.RRQ",           CHA_EV_RxC_OCCUPANCY,    UM_RXC_OCC_RRQ,          0 },
        { "RxC_INSERTS.RRQ",             CHA_EV_RxC_INSERTS,      UM_RXC_INS_RRQ,          0 },
        { "RRQ0_REJECT.ANY",             CHA_EV_RxC_RRQ0_REJECT,  UM_RXC_RETRY0_ANY,       0 },
        { "RRQ1_REJECT.ANY",             CHA_EV_RxC_RRQ1_REJECT,  UM_RXC_REJ1_ANY,         0 },
    },
    [BW_PMON_SFB_Q_WBQ] = {
        { "RxC_OCCUPANCY.WBQ",           CHA_EV_RxC_OCCUPANCY,    UM_RXC_OCC_WBQ,          0 },
        { "RxC_INSERTS.WBQ",             CHA_EV_RxC_INSERTS,      UM_RXC_INS_WBQ,          0 },  /* never read before v2.5 */
        { "WBQ0_REJECT.ANY",             CHA_EV_RxC_WBQ0_REJECT,  UM_RXC_RETRY0_ANY,       0 },
        { "WBQ1_REJECT.ANY",             CHA_EV_RxC_WBQ1_REJECT,  UM_RXC_REJ1_ANY,         0 },
    },
    [BW_PMON_SFB_Q_WBQ_TOR] = {
        { "TOR_OCCUPANCY.WBQ?",          CHA_EV_TOR_OCCUPANCY,    TOR_UMASK_WBQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },  /* undocumented, never read: plan G-Q6 */
        { "TOR_INSERTS.WBQ",             CHA_EV_TOR_INSERTS,      TOR_UMASK_WBQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.IRQ_IA",          CHA_EV_TOR_INSERTS,      TOR_UMASK_IRQ_IA,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },  /* closure against .IA (plan E9) */
        { "TOR_INSERTS.EVICT",           CHA_EV_TOR_INSERTS,      TOR_UMASK_EVICT,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    [BW_PMON_SFB_Q_TOR_ALL] = {
        { "TOR_OCCUPANCY.ALL?",          CHA_EV_TOR_OCCUPANCY,    TOR_UMASK_ALL,           BW_TOR_EXT(TOR_XTRA_NOFILT) },  /* undocumented: plan G-Q6 */
        { "TOR_INSERTS.ALL",             CHA_EV_TOR_INSERTS,      TOR_UMASK_ALL,           BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.IA",              CHA_EV_TOR_INSERTS,      TOR_UMASK_IA,            BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_INSERTS.PRQ_NON_IOSF",    CHA_EV_TOR_INSERTS,      TOR_UMASK_PRQ_NON_IOSF,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    [BW_PMON_SFB_Q_SF_STATE] = {
        { "SF_EVICTION.M",               CHA_EV_SF_EVICTION,      UM_SF_EVICTION_M,        0 },
        { "SF_EVICTION.E",               CHA_EV_SF_EVICTION,      UM_SF_EVICTION_E,        0 },
        { "SF_EVICTION.S",               CHA_EV_SF_EVICTION,      UM_SF_EVICTION_S,        0 },
        { "LLC_VICTIMS.M_STATE",         CHA_EV_LLC_VICTIMS,      UM_LLC_VICTIMS_M,        0 },
    },

    /* ==== tier 2: the reason bits, four to a group (plan section 4.2) ======
     * Set 0 is the CREDIT reasons and set 1 the STRUCTURAL ones; eight events
     * share each table, so one pair of macros builds every group.  plat_msr.h
     * warns that the guide's wording for some set-1 bits may be negated, so
     * these groups REPORT which bit fired and this file translates nothing. */
#define SFB_Q_SET0_A(ev, tag) { \
        { tag ".AD_REQ_VN0", ev, UM_RXC_RETRY0_AD_REQ_VN0, 0 }, \
        { tag ".AD_RSP_VN0", ev, UM_RXC_RETRY0_AD_RSP_VN0, 0 }, \
        { tag ".BL_RSP_VN0", ev, UM_RXC_RETRY0_BL_RSP_VN0, 0 }, \
        { tag ".BL_WB_VN0",  ev, UM_RXC_RETRY0_BL_WB_VN0,  0 } }
#define SFB_Q_SET0_B(ev, tag) { \
        { tag ".BL_NCB_VN0", ev, UM_RXC_RETRY0_BL_NCB_VN0, 0 }, \
        { tag ".BL_NCS_VN0", ev, UM_RXC_RETRY0_BL_NCS_VN0, 0 }, \
        { tag ".AK_NON_UPI", ev, UM_RXC_RETRY0_AK_NON_UPI, 0 }, \
        { tag ".IV_NON_UPI", ev, UM_RXC_RETRY0_IV_NON_UPI, 0 } }
#define SFB_Q_SET1_A(ev, tag) { \
        { tag ".ANY0",       ev, UM_RXC_REJ1_ANY0,       0 }, \
        { tag ".HA",         ev, UM_RXC_REJ1_HA,         0 }, \
        { tag ".LLC_VICTIM", ev, UM_RXC_REJ1_LLC_VICTIM, 0 }, \
        { tag ".SF_VICTIM",  ev, UM_RXC_REJ1_SF_VICTIM,  0 } }
#define SFB_Q_SET1_B(ev, tag) { \
        { tag ".VICTIM",        ev, UM_RXC_REJ1_VICTIM,        0 }, \
        { tag ".LLC_OR_SF_WAY", ev, UM_RXC_REJ1_LLC_OR_SF_WAY, 0 }, \
        { tag ".ALLOW_SNP",     ev, UM_RXC_REJ1_ALLOW_SNP,     0 }, \
        { tag ".PA_MATCH",      ev, UM_RXC_REJ1_PA_MATCH,      0 } }

    [BW_PMON_SFB_Q_IRQ_REJ1A] = SFB_Q_SET1_A(CHA_EV_RxC_IRQ1_REJECT, "IRQ1_REJECT"),    /* pass 55 */
    [BW_PMON_SFB_Q_IRQ_REJ1B] = SFB_Q_SET1_B(CHA_EV_RxC_IRQ1_REJECT, "IRQ1_REJECT"),    /* pass 56 */
    [BW_PMON_SFB_Q_IRQ_REJ0A] = SFB_Q_SET0_A(CHA_EV_RxC_IRQ0_REJECT, "IRQ0_REJECT"),    /* pass 57 */
    [BW_PMON_SFB_Q_IRQ_REJ0B] = SFB_Q_SET0_B(CHA_EV_RxC_IRQ0_REJECT, "IRQ0_REJECT"),    /* pass 58 */
    [BW_PMON_SFB_Q_PRQ_REJ1A] = SFB_Q_SET1_A(CHA_EV_RxC_PRQ1_REJECT, "PRQ1_REJECT"),    /* pass 59 */
    [BW_PMON_SFB_Q_PRQ_REJ1B] = SFB_Q_SET1_B(CHA_EV_RxC_PRQ1_REJECT, "PRQ1_REJECT"),    /* pass 60 */
    [BW_PMON_SFB_Q_PRQ_REJ0A] = SFB_Q_SET0_A(CHA_EV_RxC_PRQ0_REJECT, "PRQ0_REJECT"),    /* pass 61 */
    [BW_PMON_SFB_Q_PRQ_REJ0B] = SFB_Q_SET0_B(CHA_EV_RxC_PRQ0_REJECT, "PRQ0_REJECT"),    /* pass 62 */
    [BW_PMON_SFB_Q_IPQ_REJ1A] = SFB_Q_SET1_A(CHA_EV_RxC_IPQ1_REJECT, "IPQ1_REJECT"),    /* pass 63 */
    [BW_PMON_SFB_Q_IPQ_REJ1B] = SFB_Q_SET1_B(CHA_EV_RxC_IPQ1_REJECT, "IPQ1_REJECT"),    /* pass 64 */
    [BW_PMON_SFB_Q_IPQ_REJ0A] = SFB_Q_SET0_A(CHA_EV_RxC_IPQ0_REJECT, "IPQ0_REJECT"),    /* pass 65 */
    [BW_PMON_SFB_Q_IPQ_REJ0B] = SFB_Q_SET0_B(CHA_EV_RxC_IPQ0_REJECT, "IPQ0_REJECT"),    /* pass 66 */
    [BW_PMON_SFB_Q_RRQ_REJ1A] = SFB_Q_SET1_A(CHA_EV_RxC_RRQ1_REJECT, "RRQ1_REJECT"),    /* pass 67 */
    [BW_PMON_SFB_Q_RRQ_REJ1B] = SFB_Q_SET1_B(CHA_EV_RxC_RRQ1_REJECT, "RRQ1_REJECT"),    /* pass 68 */
    [BW_PMON_SFB_Q_RRQ_REJ0A] = SFB_Q_SET0_A(CHA_EV_RxC_RRQ0_REJECT, "RRQ0_REJECT"),    /* pass 69 */
    [BW_PMON_SFB_Q_RRQ_REJ0B] = SFB_Q_SET0_B(CHA_EV_RxC_RRQ0_REJECT, "RRQ0_REJECT"),    /* pass 70 */
    [BW_PMON_SFB_Q_WBQ_REJ1A] = SFB_Q_SET1_A(CHA_EV_RxC_WBQ1_REJECT, "WBQ1_REJECT"),    /* pass 71 */
    [BW_PMON_SFB_Q_WBQ_REJ1B] = SFB_Q_SET1_B(CHA_EV_RxC_WBQ1_REJECT, "WBQ1_REJECT"),    /* pass 72 */
    [BW_PMON_SFB_Q_WBQ_REJ0A] = SFB_Q_SET0_A(CHA_EV_RxC_WBQ0_REJECT, "WBQ0_REJECT"),    /* pass 73 */
    [BW_PMON_SFB_Q_WBQ_REJ0B] = SFB_Q_SET0_B(CHA_EV_RxC_WBQ0_REJECT, "WBQ0_REJECT"),    /* pass 74 */
    [BW_PMON_SFB_Q_ISMQ_REJ0A] = SFB_Q_SET0_A(CHA_EV_RxC_ISMQ0_REJECT, "ISMQ0_REJECT"), /* pass 75 */
    [BW_PMON_SFB_Q_ISMQ_REJ0B] = SFB_Q_SET0_B(CHA_EV_RxC_ISMQ0_REJECT, "ISMQ0_REJECT"), /* pass 76 */
    [BW_PMON_SFB_Q_ISMQ_RETRY0A] = SFB_Q_SET0_A(CHA_EV_RxC_ISMQ0_RETRY, "ISMQ0_RETRY"), /* pass 77 */
    [BW_PMON_SFB_Q_ISMQ_RETRY0B] = SFB_Q_SET0_B(CHA_EV_RxC_ISMQ0_RETRY, "ISMQ0_RETRY"), /* pass 78 */
    /* Pass 79: the ISMQ's set 1 carries only two bits (ANY0, HA), so its
     * reject and retry halves share one group instead of taking four. */
    [BW_PMON_SFB_Q_ISMQ_SET1] = {
        { "ISMQ1_REJECT.ANY0", CHA_EV_RxC_ISMQ1_REJECT, UM_RXC_REJ1_ANY0, 0 },
        { "ISMQ1_REJECT.HA",   CHA_EV_RxC_ISMQ1_REJECT, UM_RXC_REJ1_HA,   0 },
        { "ISMQ1_RETRY.ANY0",  CHA_EV_RxC_ISMQ1_RETRY,  UM_RXC_REJ1_ANY0, 0 },
        { "ISMQ1_RETRY.HA",    CHA_EV_RxC_ISMQ1_RETRY,  UM_RXC_REJ1_HA,   0 },
    },
    [BW_PMON_SFB_Q_REQQ_RETRY0A] = SFB_Q_SET0_A(CHA_EV_RxC_REQ_Q0_RETRY, "REQ_Q0_RETRY"), /* pass 80 */
    [BW_PMON_SFB_Q_REQQ_RETRY0B] = SFB_Q_SET0_B(CHA_EV_RxC_REQ_Q0_RETRY, "REQ_Q0_RETRY"), /* pass 81 */
    [BW_PMON_SFB_Q_REQQ_RETRY1A] = SFB_Q_SET1_A(CHA_EV_RxC_REQ_Q1_RETRY, "REQ_Q1_RETRY"), /* pass 82 */
    [BW_PMON_SFB_Q_REQQ_RETRY1B] = SFB_Q_SET1_B(CHA_EV_RxC_REQ_Q1_RETRY, "REQ_Q1_RETRY"), /* pass 83 */
    [BW_PMON_SFB_Q_OTHER_RETRY0A] = SFB_Q_SET0_A(CHA_EV_RxC_OTHER0_RETRY, "OTHER0_RETRY"), /* pass 84 */
    [BW_PMON_SFB_Q_OTHER_RETRY0B] = SFB_Q_SET0_B(CHA_EV_RxC_OTHER0_RETRY, "OTHER0_RETRY"), /* pass 85 */
    [BW_PMON_SFB_Q_OTHER_RETRY1A] = SFB_Q_SET1_A(CHA_EV_RxC_OTHER1_RETRY, "OTHER1_RETRY"), /* pass 86 */
    [BW_PMON_SFB_Q_OTHER_RETRY1B] = SFB_Q_SET1_B(CHA_EV_RxC_OTHER1_RETRY, "OTHER1_RETRY"), /* pass 87 */

    /* ---- QUEUE-CHAIN CENSUS: the DATA half of the source tile's egress ----
     * (ds 2026-09-04 section 5.1 row 4.)  sfb_cms_tx_h / sfb_cms_tx_v (passes
     * 20 and 21) carry the AD pair, i.e. the REQUEST leaving the tile.  A
     * streaming store's 64 B travel on BL, so on the `nt` kernel the wait
     * these two groups time is the one the AD pair cannot see.  sfb_cms_tx_bl
     * (pass 22) is not a substitute: it pairs a HORZ occupancy with a VERT
     * inserts, so no residency can be formed from it.
     *
     * Occupancy goes in slot 0 in both, per plat_msr.h's "one occupancy per
     * group, and it goes first" rule (the CMS counter restriction is
     * undocumented and two occupancies in one group has already produced a
     * wrong number here once). */
    [BW_PMON_CMS_TX_H_BL] = {
        { "TxR_HORZ_OCCUPANCY.BL_ALL",   CMS_EV_TxR_HORZ_OCCUPANCY,   UM_CMS_BL_ALL, 0 },
                                              /* occupancy class -> slot 0 */
        { "TxR_HORZ_INSERTS.BL_ALL",     CMS_EV_TxR_HORZ_INSERTS,     UM_CMS_BL_ALL, 0 },
        { "TxR_HORZ_CYCLES_FULL.BL_ALL", CMS_EV_TxR_HORZ_CYCLES_FULL, UM_CMS_BL_ALL, 0 },
        { "TxR_HORZ_STARVED.BL_ALL",     CMS_EV_TxR_HORZ_STARVED,
          UM_CMS_STARVED_BL_ALL, 0 },              /* 0x04 here, NOT 0x44 */
    },
    [BW_PMON_CMS_TX_V_BL] = {
        { "TxR_VERT_OCCUPANCY0.BL_ALL",  CMS_EV_TxR_VERT_OCCUPANCY0,  UM_CMS_VERT_BL_ALL, 0 },
                                              /* occupancy class -> slot 0 */
        { "TxR_VERT_INSERTS0.BL_ALL",    CMS_EV_TxR_VERT_INSERTS0,    UM_CMS_VERT_BL_ALL, 0 },
        { "TxR_VERT_CYCLES_FULL0.BL_ALL",CMS_EV_TxR_VERT_CYCLES_FULL0,UM_CMS_VERT_BL_ALL, 0 },
        { "TxR_VERT_STARVED0.BL_ALL",    CMS_EV_TxR_VERT_STARVED0,    UM_CMS_VERT_BL_ALL, 0 },
                                              /* the VERT STARVED event does
                                               * NOT re-map its low bits --
                                               * contrast the HORZ twin above
                                               * (plat_msr.h). */
    },
    /* ---- rsf_bwlat (ds 2026-09-05 s5.1; see bw_pmon.h) ------------------ */
    [BW_PMON_RS_IPQ] = {
        { "TOR_OCCUPANCY.IPQ", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IPQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },                   /* ctr0-only event */
        { "TOR_INSERTS.IPQ",   CHA_EV_TOR_INSERTS,   TOR_UMASK_IPQ,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "TOR_INSERTS.IA",    CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "SNOOPS_SENT.ALL",   CHA_EV_SNOOPS_SENT,
          SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    },
    [BW_PMON_TOR_CXL_IA] = {
        { "TOR_OCCUPANCY.IA",        CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },                       /* ctr0-only event */
        { "TOR_INSERTS.IA",          CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA) },
        { "TOR_INSERTS.IA.CXL_MEM",  CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_CXL_MEM_ACC) },
        { "TOR_INSERTS.IA_MISS_DRD", CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_MISS_DRD) },
    },
    /* ---- ntw_nail (ds 2026-09-05 s5): the directory, per op ------------
     * No occupancy event: four plain counts.  A read that finds the line
     * clean books one NO_SNP; a full-line store that reads no memory books
     * neither; a remote requester that takes a copy books one UPDATE.HA
     * (dir I -> A, event 12).  Tables 2-81 / 2-82. */
    [BW_PMON_DIR] = {
        { "DIR_LOOKUP.SNP",    CHA_EV_DIR_LOOKUP, UM_DIR_LOOKUP_SNP,    0 },
        { "DIR_LOOKUP.NO_SNP", CHA_EV_DIR_LOOKUP, UM_DIR_LOOKUP_NO_SNP, 0 },
        { "DIR_UPDATE.HA",     CHA_EV_DIR_UPDATE, UM_DIR_UPDATE_HA,     0 },
        { "DIR_UPDATE.TOR",    CHA_EV_DIR_UPDATE, UM_DIR_UPDATE_TOR,    0 },
    },

    /* ==== llc_counter_smoke (ds 2026-09-11-llc-counter-smoke s5.2) =========
     * Twelve groups with one job: run once on each smoke load row, and come
     * back with a verdict per slot (alive / dead / ambient_only /
     * unexplained) before any breakdown pass relies on the counter.  The
     * slot names are the vocabulary of both 2026-09-11 ds documents and of
     * the smoke's verdict.csv, so they are words, not EVENT.UMASK spellings.
     * Every encoding comes from the L0 macros (plat_msr.h), which cite the
     * guide's table for each value.
     *
     * LLC_LOOKUP slots carry a nonzero state, request type, source and home
     * field (Table 2-74's AND rule) and both homes (0x1800), EXCEPT
     * llc_wr_manual_local: that is the guide's WRITE_LOCAL (0x842) copied
     * verbatim, as a cross-check of llc_wr_local on a locally homed row. */
#define BW_LLC_EXT(xtra)  (((uint64_t)(xtra)) << LLC_XTRA_SHIFT)
    [BW_PMON_LLC_WR_STATE] = {
        { "llc_wr_any",  CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          BW_LLC_EXT(LLC_XTRA_WR_ALL) },
        { "llc_wr_miss", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_I,
          BW_LLC_EXT(LLC_XTRA_WR_ALL) },
        { "llc_wr_m",    CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_M,
          BW_LLC_EXT(LLC_XTRA_WR_ALL) },
        { "llc_wr_es",   CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_E | UM_LLC_LOOKUP_S,
          BW_LLC_EXT(LLC_XTRA_WR_ALL) },
    },
    [BW_PMON_LLC_WR_SRC] = {
        { "llc_wr_local",        CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          BW_LLC_EXT(LLC_XTRA_BIT_WRITES | LLC_XTRA_BIT_LOCAL
                     | LLC_XTRA_HOM_BOTH) },                       /* 0x1842 */
        { "llc_wr_rnosnp",       CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          BW_LLC_EXT(LLC_XTRA_BIT_WRITES | LLC_XTRA_BIT_REMOTE_NOSNP
                     | LLC_XTRA_HOM_BOTH) },                       /* 0x1C02 */
        { "llc_wr_rsnp",         CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          BW_LLC_EXT(LLC_XTRA_BIT_WRITES | LLC_XTRA_BIT_REMOTE_SNP
                     | LLC_XTRA_HOM_BOTH) },                       /* 0x1A02 */
        { "llc_wr_manual_local", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          BW_LLC_EXT(LLC_XTRA_WRITE_LOCAL) },                      /* 0x0842 */
    },
    [BW_PMON_LLC_REQ_CLASS] = {
        { "llc_drd_any",   CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          BW_LLC_EXT(LLC_XTRA_DRD_ALL) },
        { "llc_rfo_any",   CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          BW_LLC_EXT(LLC_XTRA_RFO_ALL) },
        { "llc_flush_any", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          BW_LLC_EXT(LLC_XTRA_FLUSH_ALL) },
        { "llc_crd_any",   CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_ALL,
          BW_LLC_EXT(LLC_XTRA_CRD_ALL) },
    },
    /* llc_wr_miss2 is llc_wr_miss's encoding bit for bit, in another group:
     * the smoke checks the two windows agree (ds s5.2 "cross-check"). */
    [BW_PMON_LLC_MISS_CLASS] = {
        { "llc_miss_all", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_I,
          BW_LLC_EXT(LLC_XTRA_ANY_ALL) },                  /* guide MISS_ALL */
        { "llc_drd_miss", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_I,
          BW_LLC_EXT(LLC_XTRA_DRD_ALL) },            /* guide DATA_READ_MISS */
        { "llc_rfo_miss", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_I,
          BW_LLC_EXT(LLC_XTRA_RFO_ALL) },
        { "llc_wr_miss2", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_I,
          BW_LLC_EXT(LLC_XTRA_WR_ALL) },
    },
    /* ALL is 0x0F WITH umask_ext 0: a nonzero ext would make it LOCAL_ALL or
     * REMOTE_ALL (plat_msr.h).  F is not programmed -- it folds into S here. */
    [BW_PMON_LLC_VICTIMS_STATE] = {
        { "llc_vic_m",   CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_M,   0 },
        { "llc_vic_e",   CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_E,   0 },
        { "llc_vic_s",   CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_S,   0 },
        { "llc_vic_all", CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_ALL, 0 },
    },
    [BW_PMON_LLC_VICTIMS_SRC] = {
        { "llc_vic_ia",     CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_IA,  0 },
        { "llc_vic_io",     CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_IO,  0 },
        { "llc_vic_local",  CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_ALL,
          LLC_VICTIMS_XTRA_LOCAL },
        { "llc_vic_remote", CHA_EV_LLC_VICTIMS, UM_LLC_VICTIMS_ALL,
          LLC_VICTIMS_XTRA_REMOTE },
    },
    /* Slots 2-3 are the core write-back's own TOR insert and the all-queue
     * denominator, so a WB_PUSH count can be read against both. */
    [BW_PMON_WB_PUSH] = {
        { "wbpush_llc",        CHA_EV_WB_PUSH_MTOI, UM_WB_PUSH_LLC, 0 },
        { "wbpush_mem",        CHA_EV_WB_PUSH_MTOI, UM_WB_PUSH_MEM, 0 },
        { "tor_ins_ia_wbmtoi", CHA_EV_TOR_INSERTS,  TOR_UMASK_IA,
          BW_TOR_EXT(TOR_XTRA_IA_WBMTOI) },
        { "tor_ins_all",       CHA_EV_TOR_INSERTS,  TOR_UMASK_ALL,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    [BW_PMON_HA_MISC] = {
        { "misc_rspi_fse",  CHA_EV_MISC, UM_MISC_RSPI_WAS_FSE, 0 },
        { "misc_wc_alias",  CHA_EV_MISC, UM_MISC_WC_ALIASING,  0 },
        { "misc_rfo_hit_s", CHA_EV_MISC, UM_MISC_RFO_HIT_S,    0 },
        { "misc_cv0_pref",  CHA_EV_MISC,
          UM_MISC_CV0_PREF_VIC | UM_MISC_CV0_PREF_MISS, 0 },
    },
    [BW_PMON_MISC2_LLC] = {
        { "misc2_rmw_llc_cv", CHA_EV_MISC2, UM_MISC2_RMW_LLC_LATE_CV, 0 },
        { "misc2_gotrk_ins",  CHA_EV_MISC2, UM_MISC2_GOTRK_INSERT,    0 },
        { "misc2_gotrck_in",  CHA_EV_MISC2, UM_MISC2_GOTRCK_IN,       0 },
        { "misc2_gt1_akc",    CHA_EV_MISC2, UM_MISC2_GT_ONE_AKC_CRD,  0 },
    },
    /* THE EVICT A/B (ds s5.3 G6).  TOR_INSERTS.EVICT's xtra is all
     * don't-care in Table 2-124, so NOFILT (slot 1) and 0 (slot 2) should
     * read the same; whichever is nonzero is the right encoding.  Occupancy
     * in slot 0 because 0x36 is counter-0-only. */
    [BW_PMON_TOR_EVICT_AB] = {
        { "tor_occ_evict",     CHA_EV_TOR_OCCUPANCY, TOR_UMASK_EVICT,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },                   /* ctr0-only event */
        { "tor_ins_evict_nf",  CHA_EV_TOR_INSERTS,   TOR_UMASK_EVICT,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
        { "tor_ins_evict_x0",  CHA_EV_TOR_INSERTS,   TOR_UMASK_EVICT, 0 },
        { "tor_ins_llcvictim", CHA_EV_TOR_INSERTS,   TOR_UMASK_ALL,
          BW_TOR_EXT(TOR_XTRA_ISMQ_LLCVICTIM) },
    },
    /* tor_ins_llcvictim2 repeats tor_evict_ab slot 3 byte for byte, so the
     * two windows can be compared (ds s5.3 G4). */
    [BW_PMON_TOR_VICTIM_OPC] = {
        { "tor_ins_victim",     CHA_EV_TOR_INSERTS, TOR_UMASK_ALL,
          BW_TOR_EXT(TOR_XTRA_ISMQ_VICTIM) },
        { "tor_ins_evict_llcv", CHA_EV_TOR_INSERTS, TOR_UMASK_EVICT,
          BW_TOR_EXT(TOR_XTRA_ISMQ_LLCVICTIM) },
        { "tor_ins_llcvictim2", CHA_EV_TOR_INSERTS, TOR_UMASK_ALL,
          BW_TOR_EXT(TOR_XTRA_ISMQ_LLCVICTIM) },
        { "tor_ins_all2",       CHA_EV_TOR_INSERTS, TOR_UMASK_ALL,
          BW_TOR_EXT(TOR_XTRA_NOFILT) },
    },
    [BW_PMON_HITME_WB] = {
        { "hitme_lk_read",      CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_READ,     0 },
        { "hitme_lk_write",     CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_WRITE,    0 },
        { "hitme_hit_wbmtoe",   CHA_EV_HITME_HIT,    UM_HITME_HIT_WBMTOE,      0 },
        { "hitme_hit_wbmtoi_s", CHA_EV_HITME_HIT,    UM_HITME_HIT_WBMTOI_OR_S, 0 },
    },
#undef BW_LLC_EXT
};

const char *const BW_PMON_GROUP_NAMES[BW_PMON_NGROUPS] = {
    [BW_PMON_FLOW]  = "flow",
    [BW_PMON_OCC]   = "occ",
    [BW_PMON_SNOOP] = "snoop",
    [BW_PMON_SRC]   = "src",
    [BW_PMON_SRC_CLEAN] = "src_clean",
    [BW_PMON_TORQ]  = "torq",
    [BW_PMON_TORQ_REMOTE] = "torq_remote",
    [BW_PMON_TORQ_WBQ]    = "torq_wbq",
    [BW_PMON_TOR_DRD] = "tor_drd",
    [BW_PMON_TOR_CLFLUSH] = "tor_clflush",
    [BW_PMON_TOR_RFO]     = "tor_rfo",
    [BW_PMON_TOR_WBMTOI]  = "tor_wbmtoi",
    /* host self-load threads ds 2026-09-03 section 4.2 */
    [BW_PMON_TOR_WCILF]   = "tor_wcilf",
    [BW_PMON_TOR_OWN]     = "tor_own",
    [BW_PMON_IRQ_OWN]     = "irq_own",
    [BW_PMON_INGRESS] = "ingress",
    [BW_PMON_PRQ]     = "prq",
    [BW_PMON_TORQ_CXL] = "torq_cxl",
    [BW_PMON_PRQ_OCC]  = "prq_occ",
    [BW_PMON_ALL_OCC]  = "all_occ",
    [BW_PMON_SFB_INGRESS_IRQ] = "sfb_ingress_irq",
    [BW_PMON_SFB_INGRESS_PRQ] = "sfb_ingress_prq",
    [BW_PMON_SFB_INGRESS_RRQ] = "sfb_ingress_rrq",
    [BW_PMON_SFB_REASON_IRQ]  = "sfb_reason_irq",
    [BW_PMON_SFB_REASON_PRQ]  = "sfb_reason_prq",
    [BW_PMON_SFB_REASON_RRQ]  = "sfb_reason_rrq",
    [BW_PMON_SFB_CREDIT_IRQ]  = "sfb_credit_irq",
    [BW_PMON_SFB_CREDIT_PRQ]  = "sfb_credit_prq",
    [BW_PMON_SFB_CREDIT_RRQ]  = "sfb_credit_rrq",
    [BW_PMON_SFB_SF_STATE]    = "sfb_sf_state",
    /* ---- v2.3 queue census (ds 2026-08-25 update §5).  The names are the
     * ds's group names verbatim: they are what --pmon-passes resolves to in
     * the manifest, what raw/pmon_passes.csv writes in its `group` column and
     * what the results index quotes, so a rename is a break across four
     * artefacts.  The two pass-11 flavours are the only names the ds does not
     * spell, and they follow the pass-1 family's `_irq` / `_prq` convention. */
    [BW_PMON_SFB_OWN_TOR]       = "sfb_own_tor",
    [BW_PMON_SFB_OWN_REJ]       = "sfb_own_rej",
    [BW_PMON_SFB_OWN_PRESS]     = "sfb_own_press",
    [BW_PMON_SFB_ISMQ]          = "sfb_ismq",
    [BW_PMON_SFB_RETRYQ]        = "sfb_retryq",
    [BW_PMON_SFB_RXC_OCC_IRQ]   = "sfb_rxc_occ_undoc_irq",
    [BW_PMON_SFB_RXC_OCC_PRQ]   = "sfb_rxc_occ_undoc_prq",
    [BW_PMON_SFB_TOR_CLASS]     = "sfb_tor_class",
    [BW_PMON_SFB_TOR_EVICT]     = "sfb_tor_evict",
    [BW_PMON_SFB_TORQ_REMOTE2]  = "sfb_torq_remote",
    [BW_PMON_SFB_SNOOP2]        = "sfb_snoop",
    [BW_PMON_SFB_HA_MISC]       = "sfb_ha_misc",
    [BW_PMON_SFB_CMS_RX_AD]     = "sfb_cms_rx_ad",
    [BW_PMON_SFB_CMS_RX_BL]     = "sfb_cms_rx_bl",
    [BW_PMON_SFB_CMS_RX_IVAK]   = "sfb_cms_rx_ivak",
    [BW_PMON_SFB_CMS_TX_H]      = "sfb_cms_tx_h",
    [BW_PMON_SFB_CMS_TX_V]      = "sfb_cms_tx_v",
    [BW_PMON_SFB_CMS_TX_BL]     = "sfb_cms_tx_bl",
    [BW_PMON_SFB_CMS_BOUNCE]    = "sfb_cms_bounce",
    [BW_PMON_SFB_CMS_INUSE]     = "sfb_cms_inuse",
    [BW_PMON_SFB_CMS_INUSE_IVAK]= "sfb_cms_inuse_ivak",
    [BW_PMON_SFB_CMS_DISTRESS]  = "sfb_cms_distress",
    [BW_PMON_SFB_CMS_CRD]       = "sfb_cms_crd",
    [BW_PMON_SFB_CMS_ORDER]     = "sfb_cms_order",
    [BW_PMON_SFB_RRQ_OPC_CUR]   = "sfb_rrq_opc_cur",
    [BW_PMON_SFB_RRQ_OPC_DATA]  = "sfb_rrq_opc_data",
    [BW_PMON_SFB_RRQ_OPC_MIG]   = "sfb_rrq_opc_mig",
    [BW_PMON_SFB_HOME_SERVE]    = "sfb_home_serve",
    [BW_PMON_SFB_HOME_WB]       = "sfb_home_wb",
    [BW_PMON_SFB_HOME_GO]       = "sfb_home_go",
    [BW_PMON_SFB_CMS_SLOT_AB]   = "sfb_cms_slot_ab",
    [BW_PMON_SFB_HOME_PATH]     = "sfb_home_path",
    [BW_PMON_SFB_CMS_TX_V_AG]   = "sfb_cms_tx_v_ag",
    [BW_PMON_SFB_OWN_IRQ_OCC]   = "sfb_own_irq_occ",
    [BW_PMON_SFB_RESP_A]        = "sfb_resp_a",
    [BW_PMON_SFB_RESP_B]        = "sfb_resp_b",
    [BW_PMON_SFB_OSB]           = "sfb_osb",
    [BW_PMON_SFB_HITME]         = "sfb_hitme",
    [BW_PMON_SFB_Q_IRQ]             = "sfb_q_irq",
    [BW_PMON_SFB_Q_IRQ_TOR]         = "sfb_q_irq_tor",
    [BW_PMON_SFB_Q_PRQ]             = "sfb_q_prq",
    [BW_PMON_SFB_Q_PRQ_TOR]         = "sfb_q_prq_tor",
    [BW_PMON_SFB_Q_IPQ]             = "sfb_q_ipq",
    [BW_PMON_SFB_Q_IPQ_TOR]         = "sfb_q_ipq_tor",
    [BW_PMON_SFB_Q_RRQ]             = "sfb_q_rrq",
    [BW_PMON_SFB_Q_WBQ]             = "sfb_q_wbq",
    [BW_PMON_SFB_Q_WBQ_TOR]         = "sfb_q_wbq_tor",
    [BW_PMON_SFB_Q_TOR_ALL]         = "sfb_q_tor_all",
    [BW_PMON_SFB_Q_SF_STATE]        = "sfb_q_sf_state",
    [BW_PMON_SFB_Q_IRQ_REJ1A]       = "sfb_q_irq_rej1a",
    [BW_PMON_SFB_Q_IRQ_REJ1B]       = "sfb_q_irq_rej1b",
    [BW_PMON_SFB_Q_IRQ_REJ0A]       = "sfb_q_irq_rej0a",
    [BW_PMON_SFB_Q_IRQ_REJ0B]       = "sfb_q_irq_rej0b",
    [BW_PMON_SFB_Q_PRQ_REJ1A]       = "sfb_q_prq_rej1a",
    [BW_PMON_SFB_Q_PRQ_REJ1B]       = "sfb_q_prq_rej1b",
    [BW_PMON_SFB_Q_PRQ_REJ0A]       = "sfb_q_prq_rej0a",
    [BW_PMON_SFB_Q_PRQ_REJ0B]       = "sfb_q_prq_rej0b",
    [BW_PMON_SFB_Q_IPQ_REJ1A]       = "sfb_q_ipq_rej1a",
    [BW_PMON_SFB_Q_IPQ_REJ1B]       = "sfb_q_ipq_rej1b",
    [BW_PMON_SFB_Q_IPQ_REJ0A]       = "sfb_q_ipq_rej0a",
    [BW_PMON_SFB_Q_IPQ_REJ0B]       = "sfb_q_ipq_rej0b",
    [BW_PMON_SFB_Q_RRQ_REJ1A]       = "sfb_q_rrq_rej1a",
    [BW_PMON_SFB_Q_RRQ_REJ1B]       = "sfb_q_rrq_rej1b",
    [BW_PMON_SFB_Q_RRQ_REJ0A]       = "sfb_q_rrq_rej0a",
    [BW_PMON_SFB_Q_RRQ_REJ0B]       = "sfb_q_rrq_rej0b",
    [BW_PMON_SFB_Q_WBQ_REJ1A]       = "sfb_q_wbq_rej1a",
    [BW_PMON_SFB_Q_WBQ_REJ1B]       = "sfb_q_wbq_rej1b",
    [BW_PMON_SFB_Q_WBQ_REJ0A]       = "sfb_q_wbq_rej0a",
    [BW_PMON_SFB_Q_WBQ_REJ0B]       = "sfb_q_wbq_rej0b",
    [BW_PMON_SFB_Q_ISMQ_REJ0A]      = "sfb_q_ismq_rej0a",
    [BW_PMON_SFB_Q_ISMQ_REJ0B]      = "sfb_q_ismq_rej0b",
    [BW_PMON_SFB_Q_ISMQ_RETRY0A]    = "sfb_q_ismq_retry0a",
    [BW_PMON_SFB_Q_ISMQ_RETRY0B]    = "sfb_q_ismq_retry0b",
    [BW_PMON_SFB_Q_ISMQ_SET1]       = "sfb_q_ismq_set1",
    [BW_PMON_SFB_Q_REQQ_RETRY0A]    = "sfb_q_reqq_retry0a",
    [BW_PMON_SFB_Q_REQQ_RETRY0B]    = "sfb_q_reqq_retry0b",
    [BW_PMON_SFB_Q_REQQ_RETRY1A]    = "sfb_q_reqq_retry1a",
    [BW_PMON_SFB_Q_REQQ_RETRY1B]    = "sfb_q_reqq_retry1b",
    [BW_PMON_SFB_Q_OTHER_RETRY0A]   = "sfb_q_other_retry0a",
    [BW_PMON_SFB_Q_OTHER_RETRY0B]   = "sfb_q_other_retry0b",
    [BW_PMON_SFB_Q_OTHER_RETRY1A]   = "sfb_q_other_retry1a",
    [BW_PMON_SFB_Q_OTHER_RETRY1B]   = "sfb_q_other_retry1b",
    /* queue-chain census ds 2026-09-04 section 5.1 row 4 */
    [BW_PMON_CMS_TX_H_BL]           = "cms_tx_h_bl",
    [BW_PMON_CMS_TX_V_BL]           = "cms_tx_v_bl",
    /* rsf_bwlat ds 2026-09-05 section 5.1 */
    [BW_PMON_RS_IPQ]                = "rs_ipq",
    [BW_PMON_TOR_CXL_IA]            = "tor_cxl_ia",
    /* ntw_nail ds 2026-09-05 section 5 */
    [BW_PMON_DIR]                   = "dir",
    /* llc_counter_smoke ds 2026-09-11 section 5.2 (G1..G12) */
    [BW_PMON_LLC_WR_STATE]          = "llc_wr_state",
    [BW_PMON_LLC_WR_SRC]            = "llc_wr_src",
    [BW_PMON_LLC_REQ_CLASS]         = "llc_req_class",
    [BW_PMON_LLC_MISS_CLASS]        = "llc_miss_class",
    [BW_PMON_LLC_VICTIMS_STATE]     = "llc_victims_state",
    [BW_PMON_LLC_VICTIMS_SRC]       = "llc_victims_src",
    [BW_PMON_WB_PUSH]               = "wb_push",
    [BW_PMON_HA_MISC]               = "ha_misc",
    [BW_PMON_MISC2_LLC]             = "misc2_llc",
    [BW_PMON_TOR_EVICT_AB]          = "tor_evict_ab",
    [BW_PMON_TOR_VICTIM_OPC]        = "tor_victim_opc",
    [BW_PMON_HITME_WB]              = "hitme_wb",
};

int bw_pmon_sfb_pass(bw_pmon_group_t g)
{
    switch (g) {
    case BW_PMON_SFB_INGRESS_IRQ:
    case BW_PMON_SFB_INGRESS_PRQ:
    case BW_PMON_SFB_INGRESS_RRQ: return 1;
    case BW_PMON_SFB_REASON_IRQ:
    case BW_PMON_SFB_REASON_PRQ:
    case BW_PMON_SFB_REASON_RRQ:  return 2;
    case BW_PMON_SFB_CREDIT_IRQ:
    case BW_PMON_SFB_CREDIT_PRQ:
    case BW_PMON_SFB_CREDIT_RRQ:  return 3;
    case BW_PMON_SFB_SF_STATE:    return 4;
    /* ---- v2.3's census.  Pass 5 still has no group of its own (it reuses
     * pass 1's), and pass 11 is the only pass with two, so this map is
     * injective everywhere except there. */
    case BW_PMON_SFB_OWN_TOR:       return 6;
    case BW_PMON_SFB_OWN_REJ:       return 7;
    case BW_PMON_SFB_OWN_PRESS:     return 8;
    case BW_PMON_SFB_ISMQ:          return 9;
    case BW_PMON_SFB_RETRYQ:        return 10;
    case BW_PMON_SFB_RXC_OCC_IRQ:
    case BW_PMON_SFB_RXC_OCC_PRQ:   return 11;
    case BW_PMON_SFB_TOR_CLASS:     return 12;
    case BW_PMON_SFB_TOR_EVICT:     return 13;
    case BW_PMON_SFB_TORQ_REMOTE2:  return 14;
    case BW_PMON_SFB_SNOOP2:        return 15;
    case BW_PMON_SFB_HA_MISC:       return 16;
    case BW_PMON_SFB_CMS_RX_AD:     return 17;
    case BW_PMON_SFB_CMS_RX_BL:     return 18;
    case BW_PMON_SFB_CMS_RX_IVAK:   return 19;
    case BW_PMON_SFB_CMS_TX_H:      return 20;
    case BW_PMON_SFB_CMS_TX_V:      return 21;
    case BW_PMON_SFB_CMS_TX_BL:     return 22;
    case BW_PMON_SFB_CMS_BOUNCE:    return 23;
    case BW_PMON_SFB_CMS_INUSE:     return 24;
    case BW_PMON_SFB_CMS_INUSE_IVAK:return 25;
    case BW_PMON_SFB_CMS_DISTRESS:  return 26;
    case BW_PMON_SFB_CMS_CRD:       return 27;
    case BW_PMON_SFB_CMS_ORDER:     return 28;
    case BW_PMON_SFB_RRQ_OPC_CUR:   return 29;
    case BW_PMON_SFB_RRQ_OPC_DATA:  return 30;
    case BW_PMON_SFB_RRQ_OPC_MIG:   return 31;
    case BW_PMON_SFB_HOME_SERVE:    return 32;
    case BW_PMON_SFB_HOME_WB:       return 33;
    case BW_PMON_SFB_HOME_GO:       return 34;
    case BW_PMON_SFB_CMS_SLOT_AB:   return 35;
    /* ---- v2.4's egress patch (ds 2026-08-26 §3.1, §3.2) --------------- */
    case BW_PMON_SFB_HOME_PATH:     return 36;
    case BW_PMON_SFB_CMS_TX_V_AG:   return 37;
    /* ---- v2.4 patch two (egress ds §13.2) ----------------------------- */
    case BW_PMON_SFB_OWN_IRQ_OCC:   return 38;
    /* ---- v2.5 attribution (attribution ds §3.2) ----------------------- */
    case BW_PMON_SFB_RESP_A:        return 39;
    case BW_PMON_SFB_RESP_B:        return 40;
    case BW_PMON_SFB_OSB:           return 41;
    case BW_PMON_SFB_HITME:         return 42;
    /* ---- v2.5 queue census (plan section 4; the plan's numbers + 3) --- */
    case BW_PMON_SFB_Q_IRQ:               return 43;
    case BW_PMON_SFB_Q_IRQ_TOR:           return 44;
    case BW_PMON_SFB_Q_PRQ:               return 45;
    case BW_PMON_SFB_Q_PRQ_TOR:           return 46;
    case BW_PMON_SFB_Q_IPQ:               return 47;
    case BW_PMON_SFB_Q_IPQ_TOR:           return 48;
    case BW_PMON_SFB_Q_RRQ:               return 49;
    case BW_PMON_SFB_Q_WBQ:               return 51;
    case BW_PMON_SFB_Q_WBQ_TOR:           return 52;
    case BW_PMON_SFB_Q_TOR_ALL:           return 53;
    case BW_PMON_SFB_Q_SF_STATE:          return 54;
    case BW_PMON_SFB_Q_IRQ_REJ1A:         return 55;
    case BW_PMON_SFB_Q_IRQ_REJ1B:         return 56;
    case BW_PMON_SFB_Q_IRQ_REJ0A:         return 57;
    case BW_PMON_SFB_Q_IRQ_REJ0B:         return 58;
    case BW_PMON_SFB_Q_PRQ_REJ1A:         return 59;
    case BW_PMON_SFB_Q_PRQ_REJ1B:         return 60;
    case BW_PMON_SFB_Q_PRQ_REJ0A:         return 61;
    case BW_PMON_SFB_Q_PRQ_REJ0B:         return 62;
    case BW_PMON_SFB_Q_IPQ_REJ1A:         return 63;
    case BW_PMON_SFB_Q_IPQ_REJ1B:         return 64;
    case BW_PMON_SFB_Q_IPQ_REJ0A:         return 65;
    case BW_PMON_SFB_Q_IPQ_REJ0B:         return 66;
    case BW_PMON_SFB_Q_RRQ_REJ1A:         return 67;
    case BW_PMON_SFB_Q_RRQ_REJ1B:         return 68;
    case BW_PMON_SFB_Q_RRQ_REJ0A:         return 69;
    case BW_PMON_SFB_Q_RRQ_REJ0B:         return 70;
    case BW_PMON_SFB_Q_WBQ_REJ1A:         return 71;
    case BW_PMON_SFB_Q_WBQ_REJ1B:         return 72;
    case BW_PMON_SFB_Q_WBQ_REJ0A:         return 73;
    case BW_PMON_SFB_Q_WBQ_REJ0B:         return 74;
    case BW_PMON_SFB_Q_ISMQ_REJ0A:        return 75;
    case BW_PMON_SFB_Q_ISMQ_REJ0B:        return 76;
    case BW_PMON_SFB_Q_ISMQ_RETRY0A:      return 77;
    case BW_PMON_SFB_Q_ISMQ_RETRY0B:      return 78;
    case BW_PMON_SFB_Q_ISMQ_SET1:         return 79;
    case BW_PMON_SFB_Q_REQQ_RETRY0A:      return 80;
    case BW_PMON_SFB_Q_REQQ_RETRY0B:      return 81;
    case BW_PMON_SFB_Q_REQQ_RETRY1A:      return 82;
    case BW_PMON_SFB_Q_REQQ_RETRY1B:      return 83;
    case BW_PMON_SFB_Q_OTHER_RETRY0A:     return 84;
    case BW_PMON_SFB_Q_OTHER_RETRY0B:     return 85;
    case BW_PMON_SFB_Q_OTHER_RETRY1A:     return 86;
    case BW_PMON_SFB_Q_OTHER_RETRY1B:     return 87;
    default:                      return 0;
    }
}

int bw_pmon_sfb_is_ingress(bw_pmon_group_t g)
{
    return bw_pmon_sfb_pass(g) == 1;
}

bw_pmon_tid_role_t bw_pmon_sfb_tid_role(bw_pmon_group_t g)
{
    switch (g) {
    case BW_PMON_SFB_OWN_TOR:
    case BW_PMON_SFB_OWN_REJ:
    case BW_PMON_SFB_OWN_IRQ_OCC:
    /* Not ldir_sf_busy groups, but the SAME question and therefore the same
     * map: a second table keyed on group id is the tenth copy of the CHA
     * block the root CLAUDE.md warns about (host self-load threads ds
     * 2026-09-03 section 4.2). */
    case BW_PMON_TOR_OWN:
    case BW_PMON_IRQ_OWN:         return BW_PMON_TID_PROBE;
    case BW_PMON_SFB_OWN_PRESS: return BW_PMON_TID_PRESS;
    default:                    return BW_PMON_TID_NONE;
    }
}

int bw_pmon_sfb_is_census(bw_pmon_group_t g)
{
    /* The CMS groups, and only those. They are programmed in the CHA box but
     * describe that box's MESH STOP, so a per-CHA row is the reading and
     * "CHA X's value" on its own is not (ds §2's `census pass`). */
    const int p = bw_pmon_sfb_pass(g);
    /* 37 joins them (v2.4): it programs the same CMS box and its whole point
     * is the per-tile picture.  36 does NOT -- it is a CHA-internal group and
     * belongs with passes 15/16. */
    /* v2.5 (qcensus plan §12 item 5): the Q passes are censuses too, for a
     * different reason -- the zero-PRQ puzzle can only be read as a 32-tile
     * picture (plan E4 (a)), and a queue that is silent at X may be busy
     * three tiles away.  They are 43..87 with 50 unused. */
    /* The queue-chain census's two BL egress groups (ds 2026-09-04 section
     * 5.1 row 4) belong here for the ORIGINAL reason: they are CMS events in
     * the CHA box, so the reading is the 32-tile picture.  They carry no pass
     * number -- they are not ldir_sf_busy groups -- so they are named. */
    if (g == BW_PMON_CMS_TX_H_BL || g == BW_PMON_CMS_TX_V_BL) return 1;
    return (p >= 17 && p <= 28) || p == 35 || p == 37 || (p >= 43 && p <= 87);
}

int bw_pmon_sfb_is_home_only(bw_pmon_group_t g)
{
    /* The six Q-D groups. Their TOR opcode filter matches RRQ entries and not
     * PRQ ones, and on counter 3 it manufactures a hit
     * (project_tor_inserts_prq_non_iosf), so a requester-side run would return
     * a wrong number that looks right. */
    const int p = bw_pmon_sfb_pass(g);
    return p >= 29 && p <= 34;
}

int bw_pmon_sfb_is_undoc(bw_pmon_group_t g)
{
    /* Passes 11 and 38 are the only groups whose PRIMARY reading is an encoding
     * the guide does not carry, so they are the only ones whose whole read-back
     * is quarantined to the manifest. Passes 14 and 29-34 also use one
     * undocumented umask (TOR_OCCUPANCY.RRQ), but that one has already been
     * measured alive on this part and carries its own per-cell self-check, so
     * those groups report normally -- see their table comments. */
    return g == BW_PMON_SFB_RXC_OCC_IRQ || g == BW_PMON_SFB_RXC_OCC_PRQ
        || g == BW_PMON_SFB_OWN_IRQ_OCC
        /* Same undocumented RxC_OCCUPANCY.IRQ umask as pass 38, carried into
         * the host self-load ladder.  It has been measured alive on this part
         * but never documented, so a run that uses it must say so. */
        || g == BW_PMON_IRQ_OWN;
}

const char *bw_pmon_slot_name(int group, int slot)
{
    if (group < 0 || group >= BW_PMON_NGROUPS) return NULL;
    if (slot  < 0 || slot  >= CHA_MON_MAX_EVENTS) return NULL;
    const char *n = BW_PMON_GROUPS[group][slot].name;
    return (n && *n) ? n : NULL;
}

/* Sum one slot over the sampled sockets. The per-socket split is kept by the
 * sweeper's raw log; the CSV slots are socket totals. */
static double sock_sum(const double net[CHA_MON_MAX_SOCKETS][CHA_MON_MAX_EVENTS],
                       int nsock, int slot)
{
    double v = 0.0;
    for (int s = 0; s < nsock; s++) v += net[s][slot];
    return v;
}

void bw_pmon_map(int group,
                 const double net[CHA_MON_MAX_SOCKETS][CHA_MON_MAX_EVENTS],
                 int nsock, bw_pmon_res_t *out)
{
    if (!out) return;

    /* -1.0 = "this group does not carry that counter"; the sweeper writes an
     * empty CSV cell rather than a misleading 0. */
    out->tor_inserts    = -1.0;
    out->tor_occupancy  = -1.0;
    out->sf_lookup      = -1.0;
    out->dir_lookup     = -1.0;
    out->snoops_sent    = -1.0;
    out->snoop_resp_lnd = -1.0;
    out->group          = group;
    out->valid          = 0;

    if (!net || nsock < 1 || nsock > CHA_MON_MAX_SOCKETS) return;
    if (group < 0 || group >= BW_PMON_NGROUPS) return;

    switch (group) {
    case BW_PMON_FLOW:
        out->tor_inserts = sock_sum(net, nsock, 0);
        /* slot 1 = TOR_INSERTS.IA_MISS: no named slot, raw log only. */
        out->snoops_sent = sock_sum(net, nsock, 2);
        out->dir_lookup  = sock_sum(net, nsock, 3);
        break;
    case BW_PMON_OCC:
        out->tor_occupancy = sock_sum(net, nsock, 0);
        out->tor_inserts   = sock_sum(net, nsock, 1);
        out->sf_lookup     = sock_sum(net, nsock, 2);
        /* slot 3 = LLC_LOOKUP.LLC_ANY: no named slot, raw log only. */
        break;
    case BW_PMON_SNOOP:
        out->snoop_resp_lnd = sock_sum(net, nsock, 0);
        out->snoops_sent    = sock_sum(net, nsock, 1);
        /* slots 2/3 = OSB.BCST, HITME_LOOKUP.ANY: raw log only. */
        break;
    case BW_PMON_SRC:
        /* sf_lookup is the aggregate "a core held it" figure, so both SF
         * states fold into it; the E/S split that distinguishes a single
         * owner from k sharers stays visible in the per-slot notes. */
        out->sf_lookup      = sock_sum(net, nsock, 0) + sock_sum(net, nsock, 1);
        out->snoop_resp_lnd = sock_sum(net, nsock, 3);
        /* slot 2 = LLC_LOOKUP.LLC_M: no named CSV column, notes only. */
        break;
    case BW_PMON_SRC_CLEAN:
        /* sf_lookup is the aggregate SF figure again, so the two SRC groups
         * put the same quantity in the same column and a reader never has to
         * ask which group a `sf_lookup` cell came from. The clean L3 states
         * (slots 0/1) have no named column and live in the per-slot notes. */
        out->sf_lookup      = sock_sum(net, nsock, 2);
        out->snoop_resp_lnd = sock_sum(net, nsock, 3);
        break;
    case BW_PMON_TORQ:
        /* The IA pair is the host-side residency figure; the IO pair (the
         * device's) has no named column and lives in the per-slot notes, same
         * as every other slot that never made it into the CSV. */
        out->tor_occupancy = sock_sum(net, nsock, 0);
        out->tor_inserts   = sock_sum(net, nsock, 1);
        break;
    case BW_PMON_TORQ_REMOTE:
    case BW_PMON_TORQ_WBQ:
        /* No named column: the RRQ / WBQ pair must NOT reuse the IA slots, or
         * a reader could not tell which queue a tor_* cell came from.  The
         * per-slot notes carry everything. */
        out->valid = 1;
        return;
    case BW_PMON_TOR_DRD:
    case BW_PMON_TOR_CLFLUSH:
    case BW_PMON_TOR_RFO:
    case BW_PMON_TOR_WBMTOI:
    /* The host self-load ladder's three (ds 2026-09-03 section 4.2).  Same
     * rule and for a stronger reason: tor_own / irq_own are FILTERED to one
     * core, so their socket sum is one thread's traffic and filling a column
     * a reader takes for "the socket" would be wrong by the thread count. */
    case BW_PMON_TOR_WCILF:
    case BW_PMON_TOR_OWN:
    case BW_PMON_IRQ_OWN:
    case BW_PMON_INGRESS:
    case BW_PMON_PRQ:
    case BW_PMON_TORQ_CXL:
    case BW_PMON_PRQ_OCC:
    case BW_PMON_ALL_OCC:
    case BW_PMON_RS_IPQ:          /* rsf_bwlat: per-socket sums, read by slot */
    case BW_PMON_TOR_CXL_IA:
    case BW_PMON_DIR:             /* ntw_nail: four plain counts, read by slot */
    /* llc_counter_smoke (ds 2026-09-11 s5.2): read slot by slot from the
     * pm_<slot> notes by smoke_read.py; none of them is the all-IA pair. */
    case BW_PMON_LLC_WR_STATE:
    case BW_PMON_LLC_WR_SRC:
    case BW_PMON_LLC_REQ_CLASS:
    case BW_PMON_LLC_MISS_CLASS:
    case BW_PMON_LLC_VICTIMS_STATE:
    case BW_PMON_LLC_VICTIMS_SRC:
    case BW_PMON_WB_PUSH:
    case BW_PMON_HA_MISC:
    case BW_PMON_MISC2_LLC:
    case BW_PMON_TOR_EVICT_AB:
    case BW_PMON_TOR_VICTIM_OPC:
    case BW_PMON_HITME_WB:
        /* Same rule as TORQ_REMOTE: these pairs are NOT the all-IA TOR pair,
         * so they never fill the tor_* columns.  Callers that want them read
         * the slots directly (slot0 = occupancy-like, slot1 = its inserts)
         * and record the group name next to the numbers. */
        out->valid = 1;
        return;
    /* THE ldir_sf_busy PASSES ARE VALID BUT NAMED-COLUMN EMPTY, and that is
     * the whole contract.  Their reader (home_interf_probe's sfb rows) works
     * PER CHA -- CHA X, the requester-side X' and the control Y out of one
     * snapshot -- while every named column here is a SOCKET SUM.  Filling
     * tor_inserts from a socket sum on a row whose subject is one slice would
     * put a number 34 times too large in a column a reader trusts.  So the
     * slots are read directly by that probe, sfb_p1_slots() names them by
     * MEANING (the three pass-1 flavours order them differently), and the
     * CSV's cha_group column records which group produced them. */
    case BW_PMON_SFB_INGRESS_IRQ:
    case BW_PMON_SFB_INGRESS_PRQ:
    case BW_PMON_SFB_INGRESS_RRQ:
    case BW_PMON_SFB_REASON_IRQ:
    case BW_PMON_SFB_REASON_PRQ:
    case BW_PMON_SFB_REASON_RRQ:
    case BW_PMON_SFB_CREDIT_IRQ:
    case BW_PMON_SFB_CREDIT_PRQ:
    case BW_PMON_SFB_CREDIT_RRQ:
    case BW_PMON_SFB_SF_STATE:
    /* ---- v2.3's census. NONE of these map onto a named CSV column, and that
     * is by design: the fixed six-column set is schema 5's and schema 5 is
     * frozen (ds §7, "the old columns reproducing byte for byte is what gate
     * U9 judges"). Their readings go out through raw/pmon_passes.csv, which is
     * long-format and per-CHA, so a census pass's 32 rows and a tid'd pass's
     * one-core column both have somewhere to live. */
    case BW_PMON_SFB_OWN_TOR:
    case BW_PMON_SFB_OWN_REJ:
    case BW_PMON_SFB_OWN_PRESS:
    case BW_PMON_SFB_ISMQ:
    case BW_PMON_SFB_RETRYQ:
    case BW_PMON_SFB_RXC_OCC_IRQ:
    case BW_PMON_SFB_RXC_OCC_PRQ:
    case BW_PMON_SFB_TOR_CLASS:
    case BW_PMON_SFB_TOR_EVICT:
    case BW_PMON_SFB_TORQ_REMOTE2:
    case BW_PMON_SFB_SNOOP2:
    case BW_PMON_SFB_HA_MISC:
    case BW_PMON_SFB_CMS_RX_AD:
    case BW_PMON_SFB_CMS_RX_BL:
    case BW_PMON_SFB_CMS_RX_IVAK:
    case BW_PMON_SFB_CMS_TX_H:
    case BW_PMON_SFB_CMS_TX_V:
    case BW_PMON_SFB_CMS_TX_BL:
    /* The queue-chain census's two BL egress groups sit here for the SAME
     * reason as the CMS groups above them: they are per-tile readings and
     * every named column in this struct is a socket sum (ds 2026-09-04
     * section 10 item 2).  Their reader takes the slots directly. */
    case BW_PMON_CMS_TX_H_BL:
    case BW_PMON_CMS_TX_V_BL:
    case BW_PMON_SFB_CMS_BOUNCE:
    case BW_PMON_SFB_CMS_INUSE:
    case BW_PMON_SFB_CMS_INUSE_IVAK:
    case BW_PMON_SFB_CMS_DISTRESS:
    case BW_PMON_SFB_CMS_CRD:
    case BW_PMON_SFB_CMS_ORDER:
    case BW_PMON_SFB_RRQ_OPC_CUR:
    case BW_PMON_SFB_RRQ_OPC_DATA:
    case BW_PMON_SFB_RRQ_OPC_MIG:
    case BW_PMON_SFB_HOME_SERVE:
    case BW_PMON_SFB_HOME_WB:
    case BW_PMON_SFB_HOME_GO:
    case BW_PMON_SFB_CMS_SLOT_AB:
    /* v2.4's egress patch, same contract. */
    case BW_PMON_SFB_HOME_PATH:
    case BW_PMON_SFB_CMS_TX_V_AG:
    /* v2.4 patch two (egress ds §13.2), same contract. */
    case BW_PMON_SFB_OWN_IRQ_OCC:
    /* v2.5 attribution (attribution ds §3.2), same contract. */
    case BW_PMON_SFB_RESP_A:
    case BW_PMON_SFB_RESP_B:
    case BW_PMON_SFB_OSB:
    case BW_PMON_SFB_HITME:
        out->valid = 1;
        return;
    default:
        /* v2.5's queue census is 44 groups read slot by slot by their own
         * reader, so listing them here one per line would be 44 lines that
         * say nothing.  They take the same valid-but-empty contract. */
        if (bw_pmon_sfb_pass((bw_pmon_group_t)group) >= 43) {
            out->valid = 1;
            return;
        }
        return;
    }
    out->valid = 1;
}

/* ------------------------------------------------------------------------- *
 * iMC CAS / queue counters -- SOCKET AGGREGATES OVER THE L0 PER-BOX READER
 *
 * The perf_event_open box discovery that used to live here moved to
 * src/platform/plat_pmon_imc.c (L0). What is left is the summation: the
 * bandwidth harness wants "this socket's DRAM read CAS", not a vector, and
 * these two ABIs predate the per-box question. Keeping ONE discovery matters
 * because the two copies had already started to differ -- the per-box question
 * (which controller did THIS line go to, ds 2026-08-27-imc-pa-mapping) cannot
 * be answered from a sum, and a second box walk fitted to it would have been
 * the tenth CHA-block copy all over again.
 *
 * The encodings did not change: CAS_COUNT.RD 0xcf / .WR 0xf0, RPQ_INSERTS
 * 0x10/0x03, RPQ_OCCUPANCY PCH0 0x80 + PCH1 0x81, WPQ_INSERTS 0x20/0x03 are
 * now named constants in include/platform/plat_pmon_imc.h and their provenance
 * comments travelled with them.
 * ------------------------------------------------------------------------- */

/* Both aggregates are the same object with a different event table, so they
 * share one struct: `nch` keeps its old meaning (channels/boxes opened). */
struct bw_imc       { plat_imc_t *m; };
struct bw_imc_queue { plat_imc_t *m; int wr; };

static int cpu_to_socket(int cpu)
{
    char path[128];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int s = -1;
    if (fscanf(fp, "%d", &s) != 1) s = -1;
    fclose(fp);
    return s;
}

static const plat_imc_evt_t BW_IMC_EVT[2] = {
    { "cas_rd", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_RD },
    { "cas_wr", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_WR },
};

bw_imc_t *bw_imc_open(int socket)
{
    if (socket < 0) { errno = EINVAL; return NULL; }
    plat_imc_t *m = plat_imc_open(socket, BW_IMC_EVT, 2);
    /* No box opened => the perf uncore path is unavailable (no CAP_PERFMON,
     * perf_event_paranoid, or no uncore_imc PMU). The harness reports empty
     * CAS columns rather than failing the whole run. */
    if (!m) return NULL;
    bw_imc_t *b = calloc(1, sizeof(*b));
    if (!b) { plat_imc_close(m); errno = ENOMEM; return NULL; }
    b->m = m;
    return b;
}

int bw_imc_read(bw_imc_t *m, bw_imc_res_t *out)
{
    if (!m || !out) { errno = EINVAL; return -1; }
    memset(out, 0, sizeof(*out));

    plat_imc_snap_t s;
    if (plat_imc_snap(m->m, &s) != 0) return -1;
    out->nchannels = s.nbox;
    for (int b = 0; b < s.nbox; b++) {
        out->cas_read  += s.c[b][0];
        out->cas_write += s.c[b][1];
    }
    return 0;
}

double bw_imc_mux_frac(const bw_imc_t *m)
{
    return m ? plat_imc_mux_frac(m->m) : 1.0;
}

void bw_imc_close(bw_imc_t *m)
{
    if (!m) return;
    plat_imc_close(m->m);
    free(m);
}

/* RPQ_OCCUPANCY has no PCH0|PCH1 umask, so the two halves are separate slots
 * and bw_imc_queue_read() sums them -- exactly as the hand-rolled version did.
 * Four events on four counters: at the budget, not over it. */
static const plat_imc_evt_t BW_IMCQ_EVT[4] = {
    { "rpq_ins",  PLAT_IMC_EV_RPQ_INSERTS,  PLAT_IMC_UM_RPQ_INSERTS },
    { "rpq_occ0", PLAT_IMC_EV_RPQ_OCC_PCH0, PLAT_IMC_UM_RPQ_OCC     },
    { "rpq_occ1", PLAT_IMC_EV_RPQ_OCC_PCH1, PLAT_IMC_UM_RPQ_OCC     },
    { "wpq_ins",  PLAT_IMC_EV_WPQ_INSERTS,  PLAT_IMC_UM_WPQ_INSERTS },
};

/* The WRITE flavour.  Encodings verified against
 * doc/manuals/uncore_performance_monitor_guide.pdf p.161 on 2026-09-01 and
 * carried in plat_pmon_imc.h: WPQ_OCCUPANCY is one event per physical half
 * channel with no unit-mask table, exactly like RPQ_OCCUPANCY, and the two
 * halves are summed.  RPQ_INSERTS rides along as the read-side denominator so
 * a write-pressure cell can still report how many reads the same window saw. */
static const plat_imc_evt_t BW_IMCQ_EVT_WR[4] = {
    { "rpq_ins",  PLAT_IMC_EV_RPQ_INSERTS,  PLAT_IMC_UM_RPQ_INSERTS },
    { "wpq_ins",  PLAT_IMC_EV_WPQ_INSERTS,  PLAT_IMC_UM_WPQ_INSERTS },
    { "wpq_occ0", PLAT_IMC_EV_WPQ_OCC_PCH0, PLAT_IMC_UM_WPQ_OCC     },
    { "wpq_occ1", PLAT_IMC_EV_WPQ_OCC_PCH1, PLAT_IMC_UM_WPQ_OCC     },
};

bw_imc_queue_t *bw_imc_queue_open(int socket)
{
    if (socket < 0) { errno = EINVAL; return NULL; }
    plat_imc_t *m = plat_imc_open(socket, BW_IMCQ_EVT, 4);
    if (!m) return NULL;
    bw_imc_queue_t *q = calloc(1, sizeof(*q));
    if (!q) { plat_imc_close(m); errno = ENOMEM; return NULL; }
    q->m = m;
    q->wr = 0;
    return q;
}

bw_imc_queue_t *bw_imc_queue_open_wr(int socket)
{
    if (socket < 0) { errno = EINVAL; return NULL; }
    plat_imc_t *m = plat_imc_open(socket, BW_IMCQ_EVT_WR, 4);
    if (!m) return NULL;
    bw_imc_queue_t *q = calloc(1, sizeof(*q));
    if (!q) { plat_imc_close(m); errno = ENOMEM; return NULL; }
    q->m = m;
    q->wr = 1;
    return q;
}

int bw_imc_queue_read(bw_imc_queue_t *q, bw_imc_queue_res_t *out)
{
    if (!q || !out) { errno = EINVAL; return -1; }
    memset(out, 0, sizeof(*out));

    plat_imc_snap_t s;
    if (plat_imc_snap(q->m, &s) != 0) return -1;
    out->nchannels = s.nbox;
    for (int b = 0; b < s.nbox; b++) {
        out->rpq_inserts += s.c[b][0];
        if (q->wr) {
            out->wpq_inserts   += s.c[b][1];
            out->wpq_occupancy += s.c[b][2] + s.c[b][3];
        } else {
            out->rpq_occupancy += s.c[b][1] + s.c[b][2];
            out->wpq_inserts   += s.c[b][3];
        }
    }
    return 0;
}

void bw_imc_queue_close(bw_imc_queue_t *q)
{
    if (!q) return;
    plat_imc_close(q->m);
    free(q);
}

/* ------------------------------------------------------------------------- *
 * Core event sets (perf_event_open, PERF_TYPE_RAW)
 *
 * Declared HERE, above both readers that use them: bw_vcore_* opens one set on
 * ONE core (the bw-lat victim) and bw_core_pend_open_set() opens the same set
 * on EVERY worker core.  Keeping one table means the two readers can never
 * drift apart on an encoding.
 * ------------------------------------------------------------------------- */

#define BW_VCORE_NEV 4

/* slot 0 = OFFCORE_REQUESTS_OUTSTANDING.DEMAND_DATA_RD (occupancy),
 * slot 1 = OFFCORE_REQUESTS.DEMAND_DATA_RD (inserts),
 * slot 2 = CPU_CLK_UNHALTED.THREAD, slot 3 = L1D_PEND_MISS.PENDING.
 * See bw_pmon.h for the provenance (perf list --details on this machine). */
/* Event sets, selected per run (see bw_pmon.h).  Precomputed raw configs:
 * [7:0] event, [15:8] umask, bit18 edge, [31:24] cmask. */
#define BW_VC(evt, um)  ((uint64_t)(evt) | ((uint64_t)(um) << 8))
static const uint64_t BW_VCORE_SETS[BW_VCORE_NSETS][BW_VCORE_NEV] = {
    [BW_VCORE_SET_OFFCORE] = {
        BW_VC(0x20, 0x01),   /* OFFCORE_REQUESTS_OUTSTANDING.DEMAND_DATA_RD */
        BW_VC(0x21, 0x01),   /* OFFCORE_REQUESTS.DEMAND_DATA_RD             */
        BW_VC(0x3c, 0x00),   /* CPU_CLK_UNHALTED.THREAD                     */
        BW_VC(0x48, 0x01),   /* L1D_PEND_MISS.PENDING                       */
    },
    [BW_VCORE_SET_WALK] = {
        BW_VC(0x12, 0x10) | (1ULL << 24),  /* DTLB_..._MISSES.WALK_ACTIVE
                                            * (cmask 1)                     */
        BW_VC(0x12, 0x0e),   /* DTLB_LOAD_MISSES.WALK_COMPLETED             */
        BW_VC(0x3c, 0x00),   /* CPU_CLK_UNHALTED.THREAD                     */
        BW_VC(0xcb, 0x01),   /* HW_INTERRUPTS.RECEIVED                      */
    },
    [BW_VCORE_SET_CLEARS] = {
        BW_VC(0xc3, 0x02),   /* MACHINE_CLEARS.MEMORY_ORDERING (snoop kill) */
        BW_VC(0x21, 0x01),   /* OFFCORE_REQUESTS.DEMAND_DATA_RD (correlate) */
        BW_VC(0x3c, 0x00),   /* CPU_CLK_UNHALTED.THREAD                     */
        BW_VC(0xc3, 0x01) | (1ULL << 18) | (1ULL << 24),
                             /* MACHINE_CLEARS.COUNT (edge, cmask 1)        */
    },
    [BW_VCORE_SET_LEVELS] = {
        BW_VC(0xd1, 0x01),   /* MEM_LOAD_RETIRED.L1_HIT                     */
        BW_VC(0xd1, 0x02),   /* MEM_LOAD_RETIRED.L2_HIT                     */
        BW_VC(0xd1, 0x04),   /* MEM_LOAD_RETIRED.L3_HIT                     */
        BW_VC(0xd1, 0x20),   /* MEM_LOAD_RETIRED.L3_MISS                    */
    },
    [BW_VCORE_SET_XSNP] = {
        BW_VC(0xd2, 0x04),   /* MEM_LOAD_L3_HIT_RETIRED.XSNP_FWD    (HitM)  */
        BW_VC(0xd2, 0x02),   /* MEM_LOAD_L3_HIT_RETIRED.XSNP_NO_FWD         */
        BW_VC(0xd2, 0x08),   /* MEM_LOAD_L3_HIT_RETIRED.XSNP_NONE           */
        BW_VC(0xd1, 0x20),   /* MEM_LOAD_RETIRED.L3_MISS  (same slot as
                              * LEVELS, so the hit gate is unchanged)       */
    },
    /* The CROSS-SOCKET twin of XSNP.  0xd2 counts only loads that stayed on
     * package, so a far-socket forward is invisible there; 0xd3 is the L3-miss
     * data-source breakdown, which is where it lands.  See bw_pmon.h. */
    [BW_VCORE_SET_REMOTE] = {
        BW_VC(0xd3, 0x04),   /* MEM_LOAD_L3_MISS_RETIRED.REMOTE_HITM        */
        BW_VC(0xd3, 0x08),   /* MEM_LOAD_L3_MISS_RETIRED.REMOTE_FWD         */
        BW_VC(0xd3, 0x02),   /* MEM_LOAD_L3_MISS_RETIRED.REMOTE_DRAM        */
        BW_VC(0xd1, 0x20),   /* MEM_LOAD_RETIRED.L3_MISS  (same slot again) */
    },
    /* The WRITE probe's set (E8a).  Every set above counts RETIRED LOADS, so a
     * store probe reads zero on all four slots; this one watches the offcore
     * RFO queue instead.  Slots 0 and 1 are the same event and umask and
     * differ only in the cmask, on purpose -- see bw_pmon.h for what that
     * pair proves and which half of the encoding is verified. */
    [BW_VCORE_SET_RFO] = {
        BW_VC(0x20, 0x04),                   /* OFFCORE_REQUESTS_OUTSTANDING.
                                              * DEMAND_RFO (occupancy)        */
        BW_VC(0x20, 0x04) | (1ULL << 24),    /* ...CYCLES_WITH_DEMAND_RFO      */
        BW_VC(0x3c, 0x00),                   /* CPU_CLK_UNHALTED.THREAD        */
        BW_VC(0x48, 0x01),                   /* L1D_PEND_MISS.PENDING          */
    },
    /* The STREAMING-STORE probe's set (ds 2026-09-04 section 5.1 row 1').
     * NOT a residency set: there is no OFFCORE_REQUESTS_OUTSTANDING umask for
     * a streaming store on this part, so this is one COUNT plus two
     * CYCLES-FULL witnesses.  Every encoding below is verbatim from
     * `perf list --details` on this host, 2026-09-04:
     *   offcore_requests.all_requests   default_core/event=0x21,umask=0x80/
     *   l1d_pend_miss.fb_full           default_core/event=0x48,umask=0x2/
     *   cpu_clk_unhalted.thread         default_core/event=0x3c/
     *   exe_activity.bound_on_stores    default_core/event=0xa6,cmask=0x2,
     *                                                          umask=0x40/
     * The cmask on slot 3 is PART OF THE PUBLISHED ENCODING, not an
     * inference: BOUND_ON_STORES is defined as "cycles where the store buffer
     * was full", and that threshold is the cmask.  See bw_pmon.h for what
     * each slot is read as. */
    [BW_VCORE_SET_STORE] = {
        BW_VC(0x21, 0x80),                   /* OFFCORE_REQUESTS.ALL_REQUESTS */
        BW_VC(0x48, 0x02),                   /* L1D_PEND_MISS.FB_FULL          */
        BW_VC(0x3c, 0x00),                   /* CPU_CLK_UNHALTED.THREAD        */
        BW_VC(0xa6, 0x40) | (2ULL << 24),    /* EXE_ACTIVITY.BOUND_ON_STORES
                                              * (cmask 2)                      */
    },
};

/* ------------------------------------------------------------------------- *
 * Core-side pending/backpressure counters (perf_event_open, PERF_TYPE_RAW)
 * ------------------------------------------------------------------------- */

#define BW_CORE_NEV 4

static const uint8_t BW_CORE_EVT[BW_CORE_NEV]  = { 0x48, 0x20, 0x3c, 0x47 };
static const uint8_t BW_CORE_UMSK[BW_CORE_NEV] = { 0x01, 0x01, 0x00, 0x09 };
/* slot 0 = L1D_PEND_MISS.PENDING, slot 1 = OFFCORE_REQUESTS_OUTSTANDING.
 * DEMAND_DATA_RD, slot 2 = CPU_CLK_UNHALTED.THREAD, slot 3 = MEMORY_ACTIVITY.
 * STALLS_L3_MISS - see bw_pmon.h for the JSON provenance. */

/* bw_core_pend_open_set() indexes BW_VCORE_SETS with this reader's slot count,
 * so the two tables must stay the same width. */
_Static_assert(BW_CORE_NEV == BW_VCORE_NEV,
               "core-pend and vcore event sets must have the same slot count");

#define BW_CORE_MAX_CPUS 128

struct bw_core_pend {
    int fd[BW_CORE_NEV][BW_CORE_MAX_CPUS];
    int ncpu;
};

bw_core_pend_t *bw_core_pend_open(const int *cpus, int ncpus)
{
    if (!cpus || ncpus < 1) { errno = EINVAL; return NULL; }
    if (ncpus > BW_CORE_MAX_CPUS) ncpus = BW_CORE_MAX_CPUS;

    bw_core_pend_t *c = calloc(1, sizeof(*c));
    if (!c) { errno = ENOMEM; return NULL; }
    for (int e = 0; e < BW_CORE_NEV; e++)
        for (int i = 0; i < BW_CORE_MAX_CPUS; i++) c->fd[e][i] = -1;

    for (int i = 0; i < ncpus; i++) {
        int got = 0;
        for (int e = 0; e < BW_CORE_NEV; e++) {
            struct perf_event_attr at;
            memset(&at, 0, sizeof(at));
            at.type   = PERF_TYPE_RAW;
            at.size   = sizeof(at);
            at.config = BW_CORE_EVT[e] | ((uint64_t)BW_CORE_UMSK[e] << 8);
            long fd = syscall(SYS_perf_event_open, &at, -1, cpus[i], -1, 0);
            if (fd >= 0) { c->fd[e][i] = (int)fd; got++; }
        }
        if (got) c->ncpu++;
    }

    if (c->ncpu == 0) { free(c); return NULL; }
    return c;
}

bw_core_pend_t *bw_core_pend_open_set(const int *cpus, int ncpus, int set)
{
    if (!cpus || ncpus < 1 || set < 0 || set >= BW_VCORE_NSETS) {
        errno = EINVAL;
        return NULL;
    }
    if (ncpus > BW_CORE_MAX_CPUS) ncpus = BW_CORE_MAX_CPUS;

    bw_core_pend_t *c = calloc(1, sizeof(*c));
    if (!c) { errno = ENOMEM; return NULL; }
    for (int e = 0; e < BW_CORE_NEV; e++)
        for (int i = 0; i < BW_CORE_MAX_CPUS; i++) c->fd[e][i] = -1;

    /* ALL FOUR OR THAT CPU IS DROPPED.  bw_core_pend_open() keeps a CPU that
     * opened only some of its events, which is harmless for a ratio taken
     * against that same CPU's clock.  A level mix is not a ratio against a
     * clock -- it is a share of a SUM, so a CPU contributing L1_HIT but not
     * L3_MISS would silently move the hit fraction toward 1.  Drop it. */
    for (int i = 0; i < ncpus; i++) {
        int got = 0;
        for (int e = 0; e < BW_CORE_NEV; e++) {
            struct perf_event_attr at;
            memset(&at, 0, sizeof(at));
            at.type   = PERF_TYPE_RAW;
            at.size   = sizeof(at);
            at.config = BW_VCORE_SETS[set][e];
            long fd = syscall(SYS_perf_event_open, &at, -1, cpus[i], -1, 0);
            if (fd >= 0) { c->fd[e][i] = (int)fd; got++; }
        }
        if (got == BW_CORE_NEV) {
            c->ncpu++;
        } else {
            for (int e = 0; e < BW_CORE_NEV; e++)
                if (c->fd[e][i] >= 0) { close(c->fd[e][i]); c->fd[e][i] = -1; }
        }
    }

    if (c->ncpu == 0) { free(c); return NULL; }
    return c;
}

int bw_core_pend_read(bw_core_pend_t *c, bw_core_pend_res_t *out)
{
    if (!c || !out) { errno = EINVAL; return -1; }
    memset(out, 0, sizeof(*out));
    out->ncpus = c->ncpu;

    uint64_t sum[BW_CORE_NEV] = { 0, 0, 0, 0 };
    for (int e = 0; e < BW_CORE_NEV; e++) {
        for (int i = 0; i < BW_CORE_MAX_CPUS; i++) {
            uint64_t v = 0;
            int fd = c->fd[e][i];
            if (fd >= 0 && read(fd, &v, sizeof(v)) == (ssize_t)sizeof(v))
                sum[e] += v;
        }
    }
    out->l1d_pending     = sum[0];
    out->offc_outstanding = sum[1];
    out->core_clk        = sum[2];
    out->stall_l3_miss   = sum[3];
    return 0;
}

void bw_core_pend_close(bw_core_pend_t *c)
{
    if (!c) return;
    for (int e = 0; e < BW_CORE_NEV; e++)
        for (int i = 0; i < BW_CORE_MAX_CPUS; i++)
            if (c->fd[e][i] >= 0) close(c->fd[e][i]);
    free(c);
}

/* ------------------------------------------------------------------------- *
 * Victim-core demand-read residency pair (perf_event_open, PERF_TYPE_RAW)
 * ------------------------------------------------------------------------- */


struct bw_vcore {
    int fd[BW_VCORE_NEV];
};

bw_vcore_t *bw_vcore_open_set(int cpu, int set)
{
    if (cpu < 0 || set < 0 || set >= BW_VCORE_NSETS) {
        errno = EINVAL;
        return NULL;
    }

    bw_vcore_t *v = calloc(1, sizeof(*v));
    if (!v) { errno = ENOMEM; return NULL; }
    for (int e = 0; e < BW_VCORE_NEV; e++) v->fd[e] = -1;

    int got = 0;
    for (int e = 0; e < BW_VCORE_NEV; e++) {
        struct perf_event_attr at;
        memset(&at, 0, sizeof(at));
        at.type   = PERF_TYPE_RAW;
        at.size   = sizeof(at);
        at.config = BW_VCORE_SETS[set][e];
        long fd = syscall(SYS_perf_event_open, &at, -1, cpu, -1, 0);
        if (fd >= 0) { v->fd[e] = (int)fd; got++; }
    }

    /* All four or nothing: a partial set silently breaks the occ/ins ratio. */
    if (got != BW_VCORE_NEV) { bw_vcore_close(v); return NULL; }
    return v;
}

bw_vcore_t *bw_vcore_open(int cpu)
{
    return bw_vcore_open_set(cpu, BW_VCORE_SET_OFFCORE);
}

int bw_vcore_read(bw_vcore_t *v, bw_vcore_res_t *out)
{
    if (!v || !out) { errno = EINVAL; return -1; }
    memset(out, 0, sizeof(*out));
    uint64_t s[BW_VCORE_NEV] = { 0, 0, 0, 0 };
    for (int e = 0; e < BW_VCORE_NEV; e++) {
        uint64_t x = 0;
        if (v->fd[e] >= 0 && read(v->fd[e], &x, sizeof(x)) == (ssize_t)sizeof(x))
            s[e] = x;
    }
    out->offc_occ = s[0];
    out->offc_ins = s[1];
    out->clk      = s[2];
    out->l1d_pend = s[3];
    return 0;
}

void bw_vcore_close(bw_vcore_t *v)
{
    if (!v) return;
    for (int e = 0; e < BW_VCORE_NEV; e++)
        if (v->fd[e] >= 0) close(v->fd[e]);
    free(v);
}

/* ------------------------------------------------------------------------- *
 * CXL.cache H2D request-channel counters (perf_event_open)
 * ------------------------------------------------------------------------- */

#define BW_H2D_NEV 2

/* Raw encodings, deliberately: these two have no perf alias on this part; the
 * encodings are as measured, not as documented. */
static const char   *BW_H2D_PMU[BW_H2D_NEV]    = { "uncore_cxldp", "uncore_cxlcm" };
static const uint64_t BW_H2D_CONFIG[BW_H2D_NEV] = { 0x102ULL, 0x4102ULL };

struct bw_h2d {
    int fd[BW_H2D_NEV];
};

/* One PMU type per event; each carries its own cpumask (one CPU per package).
 * Pick the cpumask entry whose package is @socket, exactly like the iMC boxes. */
static int h2d_cpu_for_socket(const char *pmu, int socket)
{
    char path[128];
    snprintf(path, sizeof(path),
             "/sys/bus/event_source/devices/%s/cpumask", pmu);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[128] = {0};
    if (!fgets(line, sizeof(line), f)) { fclose(f); return -1; }
    fclose(f);

    for (char *tok = strtok(line, ", \t\n"); tok; tok = strtok(NULL, ", \t\n")) {
        int cpu = atoi(tok);
        if (cpu_to_socket(cpu) == socket) return cpu;
    }
    return -1;
}

bw_h2d_t *bw_h2d_open(int socket)
{
    if (socket < 0) { errno = EINVAL; return NULL; }

    bw_h2d_t *h = calloc(1, sizeof(*h));
    if (!h) { errno = ENOMEM; return NULL; }
    h->fd[0] = h->fd[1] = -1;

    int got = 0;
    for (int e = 0; e < BW_H2D_NEV; e++) {
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/bus/event_source/devices/%s/type", BW_H2D_PMU[e]);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int type = 0;
        if (fscanf(f, "%d", &type) != 1) type = 0;
        fclose(f);
        if (!type) continue;

        int cpu = h2d_cpu_for_socket(BW_H2D_PMU[e], socket);
        if (cpu < 0) continue;

        struct perf_event_attr at;
        memset(&at, 0, sizeof(at));
        at.type   = (uint32_t)type;
        at.size   = sizeof(at);
        at.config = BW_H2D_CONFIG[e];
        long fd = syscall(SYS_perf_event_open, &at, -1, cpu, -1, 0);
        if (fd >= 0) { h->fd[e] = (int)fd; got++; }
    }

    if (!got) { free(h); return NULL; }
    return h;
}

int bw_h2d_read(bw_h2d_t *h, bw_h2d_res_t *out)
{
    if (!h || !out) { errno = EINVAL; return -1; }
    memset(out, 0, sizeof(*out));
    for (int e = 0; e < BW_H2D_NEV; e++) {
        uint64_t v = 0;
        if (h->fd[e] >= 0 && read(h->fd[e], &v, sizeof(v)) == (ssize_t)sizeof(v)) {
            if (e == 0) { out->cxldp = v; out->cxldp_ok = 1; }
            else        { out->cxlcm = v; out->cxlcm_ok = 1; }
        }
    }
    return 0;
}

void bw_h2d_close(bw_h2d_t *h)
{
    if (!h) return;
    for (int e = 0; e < BW_H2D_NEV; e++)
        if (h->fd[e] >= 0) close(h->fd[e]);
    free(h);
}
