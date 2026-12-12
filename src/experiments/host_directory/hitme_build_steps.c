/**
 * File: src/experiments/host_directory/hitme_build_steps.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The tables and predicates declared in hitme_build_steps.h. See that
 *   header for why the two-core predicate lives beside the tables instead of
 *   inside the probe.
 */

#include <stddef.h>

#include "hitme_build_steps.h"

const arm_t ARMS[] = {
    { "first_touch",
      "no build; timed req LOAD on virgin lines (guaranteed remote + cold)",
      "net lookup~1 net hit~0; median = the remote-read reference",
      { ST_END }, 0, 0 },
    { "warm_e",
      "req pfw (RdInvOwn alloc) + load, silent self-evict; timed req LOAD",
      "median ~= first_touch (else evict failed); net HIT.EX_RDS~1",
      { ST_PFW_REQ, ST_LOAD_REQ, ST_EVICT_REQ, ST_END }, 0, 0 },
    { "cold_e",
      "req plain load (no alloc lever), silent self-evict; timed req LOAD",
      "median ~= first_touch; net hit~0 (derived miss~1)",
      { ST_LOAD_REQ, ST_EVICT_REQ, ST_END }, 0, 0 },
    { "warm_s_fwd",
      "home store M -> req load (fwd alloc) -> home load; timed req STORE",
      "net HIT.SHARED_OWNREQ~1 if the fwd converts the entry to SHARED",
      { ST_STORE_HOME, ST_LOAD_REQ, ST_LOAD_HOME, ST_END }, 1, 0 },
    { "warm_s_pp",
      "req store (RdInvOwn alloc) -> home load pulls to S; timed req STORE",
      "net HIT.SHARED_OWNREQ~1 if the pullback converts the entry to SHARED",
      { ST_STORE_REQ, ST_LOAD_HOME, ST_END }, 1, 0 },
    { "cold_s_noalloc",
      "home load E + silent evict -> req load (no fwd) -> home load; timed req STORE",
      "same final x-socket-S state, built alloc-free: net hit~0",
      { ST_LOAD_HOME, ST_EVICT_HOME, ST_LOAD_REQ, ST_LOAD_HOME, ST_END }, 1, 0 },
    { "cold_s_thrash",
      "warm_s_fwd build + thrash-lines remote pfw (capacity-evict entry); timed req STORE",
      "net hit~0 if thrash pressure exceeds per-CHA HitMe capacity",
      { ST_STORE_HOME, ST_LOAD_REQ, ST_LOAD_HOME, ST_THRASH_REQ, ST_END }, 1, 1 },
    /* ---- second generation (after the ping-pong control, 2026-07-02) ----
     * A 3 s cross-socket lock ping-pong shows HIT=12.5M/LOOKUP=27.5M: the
     * HitMe cache IS alive; MISS/UPDATE are dead events. The gen-1 warm arms
     * all ended with a HOME-side touch (to force S) — and per Table 2-86
     * DEALLOC_RSPFWDI_LOC a local request that receives a forward CONVERTS
     * (kills) the freshly allocated entry. Gen-2 warm arms allocate through
     * a cross-socket forward and then DO NOT touch the line from the home
     * socket again. */
    { "warm_e_fwd",
      "home store M -> req load (fwd ALLOC) -> req silent evict; timed req LOAD",
      "net HIT.EX_RDS~1 — alloc by forward, no local touch after",
      { ST_STORE_HOME, ST_LOAD_REQ, ST_EVICT_REQ, ST_END }, 0, 0 },
    { "warm_e_pp",
      "home store M -> req store (fwd alloc) -> req evict (dirty WB); timed req LOAD",
      "HIT iff the WbMtoI leaves the entry live (HIT.WBMTOI_OR_S in build)",
      { ST_STORE_HOME, ST_STORE_REQ, ST_EVICT_REQ, ST_END }, 0, 0 },
    { "warm_s_fwd2",
      "home store M -> req load (fwd alloc, S1 gets S/E); timed req STORE",
      "net HIT.SHARED_OWNREQ~1 if S1 got S (a ~50 ns store median => S1 got E)",
      { ST_STORE_HOME, ST_LOAD_REQ, ST_END }, 1, 0 },
    /* step-1 cold partner: IDENTICAL dir trajectory to warm_e_fwd (both
     * builds start with the dir-normalizing S0 store; both end with the line
     * E@S1 silently dropped, dir=A(S1)). The ONLY difference: the S1 load is
     * served from DRAM after the flush (no forward -> no HitMe entry) vs
     * forwarded from the S0 core's M copy (alloc). Plain cold_e inherited
     * whatever dir state the recycled page carried -> its medians wandered
     * 181..231 ns across runs (step-0 logs). */
    { "cold_e_flush",
      "home store M -> home clflush -> req load (DRAM, no alloc) -> req evict; timed req LOAD",
      "net hit~0 with the SAME dir trajectory as warm_e_fwd",
      { ST_STORE_HOME, ST_FLUSH_HOME, ST_LOAD_REQ, ST_EVICT_REQ, ST_END }, 0, 0, 0 },
    /* ---- Case-B pair (LOCAL requester; the flow HitMe was built for) ----
     * The remote pair above can only express "dir resolves to serve-from-
     * DRAM" (Case A), where the dir rides the data read and a hit saves
     * ~nothing. The BENEFIT case is "dir resolves to SNOOP another cache"
     * (Case B): the DRAM access then exists only to deliver the dir bits and
     * it serially GATES the snoop launch. On 2 sockets that flow belongs to
     * a LOCAL request hitting a remote-owned line: timed S0 load of a line
     * E@S1 -> home must learn dir=A(S1) -> snoop S1 -> forward. HitMe hit
     * short-circuits the dir wait.
     *
     * CORRECTED 2026-08-22. This comment used to say "HITME_HIT does not
     * count local requests (all its umasks say remote)", and told callers
     * to gate on DIR_LOOKUP alone. That was an inference from the umask
     * NAMES, and it is wrong -- it also pushed the setxways/maskscan
     * capacity work onto the Case-A probe for no reason. MEASURED, run
     * log/hitme_pmon_smoke/local_req_check_20260822/, 32 rounds: this
     * arm's counted window holds ONLY home-socket loads, and it reads
     * HITME_HIT = 1.0000/op warm against 0.0000/op cold (cold_l_flush),
     * with SNOOPS_SENT ~1/op in BOTH arms and iMC CAS_COUNT.RD 1.00 vs
     * 2.02 -- the miss costs exactly one extra DRAM read. The "remote" in
     * every HitMe umask describes the SUBJECT of the cached entry (a
     * remote socket holds the line), NOT the socket the request came
     * from. Both gates work here: HITME_HIT directly, DIR_LOOKUP as the
     * mirror (cold ~1/op, warm ~0).
     *
     * S1 KEEPS its copy here (no evict) — the snoop must find it. That is
     * the one structural difference from the Case-A pair, where the
     * requester MUST silently evict or its own re-read hits in its own
     * private cache and never reaches the home CHA at all. */
    { "warm_l_fwd",
      "home store M -> req load (fwd ALLOC, S1 keeps E); timed HOME LOAD (local req -> snoop S1)",
      "dir_lookup~0/op if HitMe short-circuits; snoops ~1/op in BOTH arms",
      { ST_STORE_HOME, ST_LOAD_REQ, ST_END }, 0, 0, 1 },
    { "cold_l_flush",
      "home store M -> home clflush -> req load (DRAM, no entry, S1 keeps E); timed HOME LOAD",
      "dir_snp~1/op (dir gates the snoop); snoops ~1/op in BOTH arms",
      { ST_STORE_HOME, ST_FLUSH_HOME, ST_LOAD_REQ, ST_END }, 0, 0, 1 },
    /* ---- v2.1, the remote-M construction (design spec
     * 2026-08-22-hitme-remote-m-oracle section 1.2, revised 2026-08-22
     * after P0) ----
     * TWO steps, and the first one is not decoration. v2.0 was one remote
     * store, and it MEASURED hit = 0: a remote request served from MEMORY
     * looks the HitMe cache up and allocates nothing. Table 2-86's allocating
     * event is HITME_UPDATE.RSPFWDI_REM -- a remote request served by a
     * FORWARD. So the home store goes first: the remote RdInvOwn then finds a
     * local M holder, the home CHA snoops it, the RspIFwd allocates the
     * entry, and the RFO INVALIDATES the home core's copy for free -- which
     * is why this needs no clflush step and why the remote holder ends in M
     * (the strongest directory state) rather than E/S.
     *
     * The cost of the revision: the candidates now pass through a home core,
     * so "this construction cannot pressure the home socket's local SF"
     * (spec section 1.3) drops from a property to a HYPOTHESIS -- the RFO
     * should free that SF entry, and spec P5 is what proves it. */
    { "warm_m_rem",
      "home store M -> remote store (fwd serves the RFO, RFO invalidates the "
      "home copy); timed HOME LOAD",
      "HITME_LOOKUP>=0.50, HITME_HIT>=0.85, DIR_LOOKUP<=0.20, SNOOPS_SENT~1/op",
      { ST_STORE_HOME, ST_STORE_REQ, ST_END }, 0, 0, 1 },
    /* v2.0's construction, kept as a DIAGNOSTIC. hit ~= 0 here is the
     * expected reading and one of this experiment's results; a hit would
     * mean the P0 finding needs revisiting. */
    { "warm_m_rem_nofwd",
      "remote store ONLY (served from memory, no forward); timed HOME LOAD",
      "HITME_HIT~0 -- a remote request served from memory does not allocate",
      { ST_STORE_REQ, ST_END }, 0, 0, 1 },
    /* NEGATIVE control: nothing remote ever holds the line, so there is no
     * directory entry for HitMe to cache and nothing to snoop. If this arm
     * reads HitMe traffic, the counted window is not measuring the line under
     * test (verdict oracle_not_specific). */
    { "local_only",
      "home store only, no remote holder; timed HOME LOAD",
      "HITME_LOOKUP<=0.20 and SNOOPS_SENT~0/op",
      { ST_STORE_HOME, ST_END }, 0, 0, 1 },
};

const int NUM_ARMS = (int)(sizeof(ARMS) / sizeof(ARMS[0]));

const hm_arm_t HM_ARMS[HM_A_ALL_N] = {
    /* [0, HM_A_N): the legacy selectable set. Do NOT reorder or extend it --
     * --candidate-arm all for --hitme-size / --hitme-ways means exactly these
     * three, and the settled Stage A/C results were taken with them. */
    { "alloc_fwd",      { ST_STORE_HOME, ST_LOAD_REQ, ST_END } },
    { "noalloc_dram",   { ST_STORE_HOME, ST_FLUSH_HOME, ST_LOAD_REQ, ST_END } },
    { "home_touch_kill",{ ST_STORE_HOME, ST_LOAD_REQ, ST_LOAD_HOME, ST_END } },
    /* v2.1 (spec section 4 P3). The candidate mirrors the victim: home store,
     * then remote store. The chunk size MUST stay under the home core's
     * per-set private ways (L1d 12, L2 16) -- every candidate shares
     * PA[16:6], so a chunk that overflows the home core's set loses the M
     * copy before the remote RFO arrives, that line's remote request is then
     * served from memory, and per the P0 result it allocates NOTHING. Same
     * silent "built but not built" failure v2.0 died of. --setx-chunk 8. */
    { "alloc_m_rem",    { ST_STORE_HOME, ST_STORE_REQ, ST_END } },
    /* v2's generic-pressure control, replacing noalloc_dram. In v2 the
     * equivalent of "does not allocate a HitMe entry" is "has no remote
     * holder at all", not "was read from DRAM". */
    { "local_only",     { ST_STORE_HOME, ST_END } },
};

const char *hb_step_name(step_t st)
{
    switch (st) {
    case ST_END:        return "end";
    case ST_PFW_REQ:    return "pfw_req";
    case ST_LOAD_REQ:   return "load_req";
    case ST_STORE_REQ:  return "store_req";
    case ST_LOAD_HOME:  return "load_home";
    case ST_STORE_HOME: return "store_home";
    case ST_EVICT_REQ:  return "evict_req";
    case ST_EVICT_HOME: return "evict_home";
    case ST_THRASH_REQ: return "thrash_req";
    case ST_FLUSH_HOME: return "flush_home";
    }
    return "?";
}

/* THE CONTRACT. This must list exactly the cases sx_do_step() implements --
 * see the header. ST_PFW_REQ and ST_THRASH_REQ are deliberately absent: the
 * two-core builder has no prefetchw path and no thrash buffer, and the modes
 * that use those steps (warm_e, cold_s_thrash) run through exec_step()
 * instead, which pins per step and does implement them. */
int hb_step_twocore(step_t st)
{
    switch (st) {
    case ST_END:                /* terminates a sequence; nothing to run */
    case ST_LOAD_REQ:
    case ST_STORE_REQ:
    case ST_LOAD_HOME:
    case ST_STORE_HOME:
    case ST_FLUSH_HOME:
    case ST_EVICT_REQ:
    case ST_EVICT_HOME:
        return 1;
    case ST_PFW_REQ:
    case ST_THRASH_REQ:
        return 0;
    }
    return 0;
}

int hb_build_twocore_ok(const step_t *build, step_t *bad)
{
    if (bad) *bad = ST_END;
    if (!build) return 0;
    for (int i = 0; i < MAX_STEPS; i++) {
        if (build[i] == ST_END) return 1;
        if (!hb_step_twocore(build[i])) {
            if (bad) *bad = build[i];
            return 0;
        }
    }
    return 0;                   /* ran off the end without an ST_END */
}
