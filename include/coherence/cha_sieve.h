/**
 * File: include/coherence/cha_sieve.h
 * Author: Peichen Guo
 * Description:
 *   The CHA sieve: build a group of cache lines that share ONE CHA slice and
 *   ONE local-SF set with a tracked victim line X -- WITHOUT deriving,
 *   implementing or emitting any PA->CHA / SF-set hash formula.
 *
 *   Methodology authority: doc/specs/done/2026-08-21-cha-sieve-ds.zh.md. Read it
 *   before changing anything here; the vocabulary below (victim, candidate,
 *   pool, hammer, heur, oracle, walk, k) is its §2 glossary.
 *
 *   THE TWO HALVES, AND WHY THEY ARE SPLIT
 *   --------------------------------------
 *   1. HAMMER (this module knows the CHA): read one line K times with a
 *      CLFLUSH between reads, then take the argmax of TOR_INSERTS.IA over
 *      every CHA of the home socket. That index IS the line's CHA -- a
 *      hardware read-out, not a formula. It cuts the bucket count from
 *      16 CHA x 2048 set down to 2048 sets.
 *   2. HEURISTIC (this module GUESSES the set): the lines sharing PA[16:6]
 *      with X. It is a guess imported from another SKU and is used ONLY to
 *      order the candidates. Nothing downstream may treat it as evidence.
 *
 *   The membership evidence is neither of those: it is the WALK. Loading the
 *   candidates one at a time while a hardware oracle watches X answers
 *   "did this prefix of the walk evict X from the SF?" with a counter, not
 *   with arithmetic. `k` -- the 1-based load that first moved the oracle --
 *   is the whole deliverable.
 *
 *   WHY THE ORACLE IS A CALLBACK
 *   ----------------------------
 *   Only one clst_mon_t may exist per process (its counters are static
 *   globals), and the device holder's oracle is a CLST snoop count while the
 *   host holder's is a CHA SF_EVICTION delta. Hard-wiring either would drag
 *   L1 into L2 and would fix the singleton's owner here. So the walk takes
 *   `uint64_t (*oracle)(void*)` and the caller owns whatever produces it.
 *
 *   WHAT THIS MODULE DOES NOT DO: it never claims a set index, never claims a
 *   way count, and never returns a minimal eviction set. See §10 of the spec.
 */

#ifndef COHERENCE_CHA_SIEVE_H
#define COHERENCE_CHA_SIEVE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "platform/plat_addr_map.h"
#include "platform/plat_pmon_cha.h"

/* The PA[16:6] heuristic, spelled out so no call site re-types the constant.
 * MASK selects the bits held equal to X's; STRIDE is the distance between two
 * consecutive lines that satisfy it (2^17 B). */
#define CHA_SIEVE_HEUR_MASK    0x1FFC0ULL
#define CHA_SIEVE_HEUR_STRIDE  0x20000ULL

/* Gate bits for the run's `gate_flags` column (spec §7).
 *
 * A SET BIT MEANS THE GATE PASSED, so a fully clean run reads
 * gate_flags == CHA_SIEVE_GATES_ALL (31). The inverse convention (set = the
 * gate tripped) was rejected because a run that never evaluated a gate would
 * then be indistinguishable from one that passed it. */
enum {
    CHA_SIEVE_S1        = 1,    /* hammer is unambiguous            */
    CHA_SIEVE_S2        = 2,    /* |pool_cha| >= 64                 */
    CHA_SIEVE_S3        = 4,    /* the oracle is quiet before a walk*/
    CHA_SIEVE_S4        = 8,    /* every walk found a k             */
    CHA_SIEVE_S5        = 16,   /* the k's spread <= 4              */
    CHA_SIEVE_GATES_ALL = 31
};

/* Pack the five gate verdicts (nonzero = passed) into the CSV's gate_flags. */
int cha_sieve_gate_flags(int s1, int s2, int s3, int s4, int s5);

/* Range of the VALID k's in @k[0..n) -- an entry <= 0 means "that walk found
 * no k" and is skipped. Returns max-min, or -1 when fewer than two entries
 * are valid (a spread over one sample is not a spread). */
int cha_sieve_k_spread(const int *k, int n);

/**
 * cha_sieve_heur_pa16_6 - every line of one page that shares PA[16:6] with X.
 *
 * PURE: no hardware, no globals. This is the §2 `heur`, and it ORDERS
 * candidates -- it is not evidence of anything.
 *
 * @pa_x:       the victim's physical address (need not lie in the page).
 * @page_pa:    physical base of the page to enumerate.
 * @page_bytes: its size.
 * @out:        physical addresses, ascending, 64 B aligned.
 * @max:        capacity of @out.
 *
 * X's own line is skipped when it falls inside the page. A 1 GiB page yields
 * 2^30 / 2^17 = 8192 lines, or 8191 with X excluded.
 *
 * Returns the count written, or -1 on a bad argument OR when the full set
 * would not fit in @max. Truncating silently is the failure mode this
 * refuses: a short pool reads downstream as "the heuristic is wrong".
 */
int cha_sieve_heur_pa16_6(uint64_t pa_x, uint64_t page_pa, size_t page_bytes,
                          uint64_t *out, int max);

/**
 * cha_sieve_hammer_loop - the hammer itself: K x (load; clflush; mfence).
 *
 * Separated from the counter plumbing so the two callers that own their own
 * MSR fds (src/experiments/cacheline_latency/pmon_figs.c) use the SAME loop
 * as this module instead of a third hand-copied one.
 */
void cha_sieve_hammer_loop(volatile void *line, int k);

/**
 * cha_sieve_pick - argmax of a per-CHA counter column, with the clarity gate.
 *
 * PURE. Returns the winning index, or -1 when the hammer did not clearly
 * localize:
 *   best   >= @min_best                      (the loop's own inserts landed)
 *   best   >= @min_ratio * second            (nobody else got close)
 * @min_ratio == 0 disables the runner-up test -- that is what the CHA-bucket
 * caller in pmon_figs.c historically did, and this parameter is how its
 * behaviour stays unchanged.
 *
 * @best / @second are always written (0 when @n < 1), so a caller can log the
 * raw read-out of a rejected line.
 */
int cha_sieve_pick(const uint64_t *ctr, int n, uint64_t min_best,
                   uint64_t min_ratio, uint64_t *best, uint64_t *second);

/**
 * cha_sieve_hammer - hammer one line and return its CHA on @sock.
 *
 * @h:    a programmed plat_cha_t. Slot @slot must hold TOR_INSERTS.IA.
 * @cpu:  pin here first (a core of @sock's package); < 0 means "already
 *        pinned, leave the affinity alone".
 * @k:    hammer iterations. The clarity gate is best >= k/4 and best >= 2 x
 *        second, i.e. the spec's S1.
 *
 * The shutter is closed around both snapshots and open only over the loop, so
 * ambient uncore traffic between lines contributes nothing. Costs ~2 x
 * plat_cha_snap_slot (~128 preads) plus k cache misses.
 *
 * Returns the CHA index, or -1 when the gate rejects it (or on a bad
 * argument). PREFETCHERS MUST BE OFF: adjacent-line prefetch inserts into the
 * neighbouring line's CHA too and inflates `second`.
 */
int cha_sieve_hammer(plat_cha_t *h, int sock, int slot, int cpu,
                     volatile void *line, int k,
                     uint64_t *best, uint64_t *second);

/**
 * cha_sieve_enumerate - every line of one 1 GiB window the MEASURED address
 * map says shares (@want_set, @want_cha) with the victim.
 *
 * PURE: no hardware, no globals. This is the v2 replacement for
 * cha_sieve_heur_pa16_6() -- it enumerates from a table that was measured
 * (plat_addr_map_t), not from a constant imported from another SKU. It is
 * still only an ENUMERATION: the model may enumerate, it may not conclude,
 * so every caller passes the result through cha_sieve_verify() before using
 * it as evidence (doc/opened_issues/spr_pa_mapping_and_llc_sf_sharing.md
 * section 9.2).
 *
 * @m:          the window's map. Lines outside its 1 GiB window are skipped,
 *              because plat_addr_cha_of() cannot answer for them.
 * @page_va:    virtual base of the window, matching @m->base_pa.
 * @page_bytes: its size.
 * @want_set:   the set index to hold fixed (as plat_addr_set_of() reports it,
 *              or the caller's hypothesis when the map's range is unverified).
 * @set_lo/@set_hi: the set-index bit range that @want_set is expressed in.
 * @want_cha:   the slice to hold fixed.
 * @exclude_id: a line id inside the page to skip (the victim). (uint64_t)-1
 *              excludes nothing.
 * @out/@out_id: virtual addresses and page-relative line ids, ascending.
 * @max:        capacity of @out.
 *
 * Returns the count written (may be < @max when the window runs out), or -1
 * on a bad argument.
 */
int cha_sieve_enumerate(const plat_addr_map_t *m, void *page_va,
                        size_t page_bytes, uint32_t want_set, int want_cha,
                        int set_lo, int set_hi, uint64_t exclude_id,
                        volatile uint64_t **out, uint64_t *out_id, int max);

/**
 * cha_sieve_verify - hammer every line of a candidate group and keep the
 * verdict, so a pool is a MEASUREMENT and not a prediction.
 *
 * @h/@sock/@slot/@cpu/@k: as cha_sieve_hammer().
 * @lines/@ids/@n: the group to check (@ids may be NULL, it is only logged).
 * @want_cha:  the slice every line must hammer to.
 * @csv:       (may be NULL) receives one row per line,
 *             `id,pa,cha_pred,cha_meas,best,second`. The caller writes the
 *             header and any role column.
 *
 * Returns the number of lines that measured @want_cha. A caller that needs a
 * clean pool compares that to @n and refuses to start on any mismatch: one
 * line in the wrong slice means the fill is one line short of what the
 * ladder claims, which reads downstream as a deeper structure.
 */
int cha_sieve_verify(plat_cha_t *h, int sock, int slot, int cpu,
                     volatile uint64_t *const *lines, const uint64_t *ids,
                     int n, int k, int want_cha, uint64_t page_pa,
                     const plat_addr_map_t *m, FILE *csv);

/**
 * cha_sieve_verify_ex - the same walk, with the two failure modes SEPARATED
 * and with retries.
 *
 * A line can fail for two completely different reasons and a caller that
 * cannot tell them apart must treat both as fatal:
 *
 *   WRONG      the hammer localized, and to a different slice.  The family is
 *              not what the solver said it is.  There is no acceptable number
 *              of these above zero.
 *   UNRESOLVED the hammer returned -1: no slice dominated (winner < k/4, or
 *              winner < 2x runner-up).  That is the INSTRUMENT saying it does
 *              not know -- ambient uncore traffic in the shutter window -- and
 *              it says nothing about the line.  db_pool.c has skipped these
 *              since it was written, for the same reason.
 *
 * @tries: hammer a line up to this many times while it comes back unresolved
 * (>= 1; 1 reproduces cha_sieve_verify exactly).  Only the LAST attempt of a
 * line is written to @csv, so the file stays one row per line.
 *
 * @n_wrong / @n_unresolved (either may be NULL) receive the two counts.
 * Returns the number that measured @want_cha, exactly as cha_sieve_verify
 * does, so ok + wrong + unresolved == n.
 */
int cha_sieve_verify_ex(plat_cha_t *h, int sock, int slot, int cpu,
                        volatile uint64_t *const *lines, const uint64_t *ids,
                        int n, int k, int want_cha, uint64_t page_pa,
                        const plat_addr_map_t *m, FILE *csv,
                        int tries, int *n_wrong, int *n_unresolved);

/* The hardware read-out that says whether X is still tracked. Must be cheap
 * and side-effect free -- it is polled inside the walk. */
typedef uint64_t (*cha_sieve_oracle_fn)(void *ctx);

typedef struct {
    void *const        *lines;      /* candidate VAs, IN WALK ORDER        */
    int                 n;
    cha_sieve_oracle_fn oracle;
    void               *octx;
    unsigned            settle_us;  /* pre-walk drain AND per-poll budget  */
    /* Poll the oracle every @stride loads instead of every load. 0 or 1 =
     * every load, which is what a few-hundred-line sieve pool wants. A
     * MILLION-line aggregate control cannot afford a settle_us spin per load,
     * and does not need one: raising the stride trades k's RESOLUTION (k is
     * then a multiple of @stride, i.e. the eviction happened somewhere in the
     * last @stride loads) for a walk that finishes. The value belongs in the
     * manifest, because k means a different thing at each setting. */
    unsigned            stride;
} cha_sieve_walk_cfg_t;

typedef struct {
    int      k;      /* 1-based load that first moved the oracle; -1 = never */
    uint64_t o0;     /* oracle after the pre-walk settle                     */
    uint64_t o_end;  /* oracle at the break, or after the last load          */
} cha_sieve_walk_res_t;

/**
 * cha_sieve_walk - CLFLUSH every candidate, then load them one at a time
 * until the oracle moves.
 *
 * The caller must have established X's holder BEFORE this call; the walk
 * never touches X. Every candidate is flushed first, so every load is a miss
 * that allocates a fresh SF entry -- which is the pressure being applied.
 *
 * Returns 0 (inspect out->k), or -1 on a bad argument.
 */
int cha_sieve_walk(const cha_sieve_walk_cfg_t *cfg, cha_sieve_walk_res_t *out);

#endif /* COHERENCE_CHA_SIEVE_H */
