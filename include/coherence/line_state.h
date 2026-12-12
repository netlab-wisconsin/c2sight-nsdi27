/**
 * File: include/coherence/line_state.h
 * Author: Peichen Guo
 * Description:
 *   L2: cache-line start-state construction — the ONE implementation of
 *   "put these lines into state X, held by that agent".
 *
 *   A FINDING, recorded here because the refactor plan assumed otherwise:
 *   this repo never had TWO parallel construction implementations to merge.
 *   coh_matrix derives its start states from op1-then-op2 ordering and owns
 *   no construction code; the only implementation lived inside
 *   cacheline_state_latency's host_arm.c. This module is that implementation,
 *   moved verbatim, with the cfg_t plumbing replaced by the explicit ls_cfg_t
 *   below. The construction comments moved with the code on purpose — they
 *   record WHY each build is shaped the way it is, and they are part of the
 *   measurement.
 *
 *   The four host-S builds, selected by LS_S_* (values == the historical
 *   --s-construct numbers, which appear in recorded manifests):
 *
 *     LS_S_TWO_CORE (2, DEFAULT)  device-free, same-socket: keeper E, a 2nd
 *         core on the SAME socket loads -> keeper E->S (F), co-sharer S, both
 *         kept. Verified genuine S (keeper store ~97 ns vs ~23 ns on E) and
 *         socket-symmetric.
 *     LS_S_EVICT (1)  device-free, cross-socket: the OTHER socket loads
 *         (keeper E->S), then a >LLC linear thrash on that socket drops the
 *         co-sharer's copy by replacement. clflush cannot be used -- it is a
 *         global flush that would drop the keeper too.
 *     LS_S_MATURE (3)  evict + HitMe kill, twice: settles the home directory
 *         to S and deallocates the HitMe entry. LATENCY-ONLY -- the thrash
 *         lands on the home socket and contaminates the home-side PMON.
 *     LS_S_DEVICE (0)  device-assisted: RdShared downgrades the keeper E->S,
 *         then a per-line DCOH flush removes the device co-sharer. Known
 *         hazard: on some corners this leaves E/F, not plain S -- two_core is
 *         the default for a reason.
 *
 *   The I build has three modes, selected by LS_I_* (values == the --i-construct
 *   encoding).  LS_I_PLAIN (0, DEFAULT) is the historical CLFLUSH and is what
 *   every corner in this repo used before 2026-09-04.  It does NOT control the
 *   home's in-memory directory: a flush of a line this core does not hold, or
 *   holds clean, has nothing to write back, so the home is never told and the
 *   physical frame keeps its previous owner's directory bits.  LS_I_READ and
 *   LS_I_WRITE put a load or a store in front of the flush, which is what makes
 *   the SEEDING SOCKET the directory lever.  See ls_seed_line_i in line_state.c
 *   and doc/opened_issues/d2c_return_path/.
 *
 *   The discriminators that gate this module live in
 *   tests/smoke/line_state_test.c: a keeper STORE on genuine S pays the
 *   upgrade (~97 ns) where E is a local hit (~23 ns), ratio > 3; and the
 *   evict build must actually remove the co-sharer's copy without touching
 *   the keeper's. Run that test after ANY edit here — a wrongly-built state
 *   does not produce an obviously bad number, it produces a plausible number
 *   for a different corner.
 *
 *   The callers' replay rule still applies: cacheline_state_latency's
 *   WORK−IDLE PMON replay re-drives these builds, so a change here silently
 *   changes its counter windows too.
 */

#ifndef COHERENCE_LINE_STATE_H
#define COHERENCE_LINE_STATE_H

#include <stdint.h>

#include "coherence/corner.h"
#include "device/traffic_generator.h"

/* Who is where. The caller resolves sockets/cpus; this module only acts. */
typedef struct {
    int keeper_cpu;       /* the core that ends holding the state            */
    int cosharer_cpu;     /* TWO_CORE: the 2nd core, SAME socket as keeper   */
    int disp_cpu;         /* EVICT/MATURE: the disposable co-sharer core     */
    int disp_node;        /* its NUMA node — the thrash lands there          */
    int thrash_mb;        /* EVICT/MATURE: LLC thrash size in MB (<=0 -> 64) */
    tgen_handle_t *tgen;  /* DEVICE / Sd builds; may be NULL otherwise       */
    int target_hdm;       /* TGEN_CACHE_HINT[6] for the device's requests    */
} ls_cfg_t;

/* Build-mode values are the historical --s-construct encoding. */
enum { LS_S_DEVICE = 0, LS_S_EVICT = 1, LS_S_TWO_CORE = 2, LS_S_MATURE = 3 };

/* The I build, three ways.  Values are the --i-construct encoding and appear
 * in recorded manifests, so they are stable.  PLAIN is what every corner in
 * this repo has always used and stays the default. */
enum { LS_I_PLAIN = 0, LS_I_READ = 1, LS_I_WRITE = 2 };

/* Seed ONE line from the current core: I = clflush+mfence, M = store
 * @m_value, everything else = a cacheable load (E when sole cacher).
 * The caller must already be pinned to the seeding core. */
void ls_seed_line(volatile uint64_t *w, state_e st, uint64_t m_value);

/* Same, with the I build selectable.  ls_seed_line() is this with
 * @i_mode = LS_I_PLAIN.  See line_state.c for what each mode leaves at the
 * HOME -- the point of the non-plain modes is the home's in-memory directory,
 * which a plain CLFLUSH does not touch. */
void ls_seed_line_mode(volatile uint64_t *w, state_e st, uint64_t m_value,
                       int i_mode, uint64_t i_value);

/* Just the I build (the caller already knows the state is I). */
void ls_seed_line_i(volatile uint64_t *w, int mode, uint64_t value);

/* Host-S construction over lines base+0*64 .. base+(nlines-1)*64, which the
 * seed phase just left E on the keeper. Dispatches on @mode; EVICT/MATURE
 * end with the settle spin (the thrash leaves the uncore draining, and the
 * WORK window would otherwise inherit the tail). Leaves the CALLING THREAD
 * pinned to keeper_cpu for the device-free modes, matching the historical
 * behaviour the PMON replay depends on. Pin failures follow the original
 * code: report on stderr and return with the build incomplete. */
void ls_build_shared(int mode, const ls_cfg_t *k,
                     void *base, uint64_t phys, int nlines);

/* Sd: the same device RdShared downgrade, but the device KEEPS its Shared
 * copy. Leaves TWO sharers: the keeper socket and the device DCOH. */
void ls_share_with_dev(const ls_cfg_t *k, uint64_t phys, int nlines);

/* ---- BATCH construction over an arbitrary line LIST ---------------------
 *
 * The four builds above take a page and a line count, because their one
 * caller sweeps a page. An experiment that has picked its lines out of a
 * hugepage by home CHA holds a SCATTER LIST instead, and there is nothing
 * page-shaped about it. These entry points take that list.
 *
 * They were extracted for doc/specs/2026-08-28-osb-upi-bwlat-ds.zh.md, whose
 * probe needs the two remote-M constructions and whose UPI pressure needs a
 * clean-E rearm. The remote-M half is the SAME sequence
 * cacheline_state_latency's --m-construct drives (its `fwd` pre-store loop is
 * now ls_m_pre_store_batch), so the two experiments cannot drift apart.
 *
 * WHAT EACH ONE LEAVES BEHIND, and why the order is not negotiable:
 *
 *   remote_m dram = FLUSH -> REMOTE_STORE
 *       The remote socket's RFO is served from MEMORY. The home's in-memory
 *       directory goes to A, and NO HitMe entry is allocated: a memory-served
 *       remote request allocates nothing.
 *   remote_m fwd  = FLUSH -> HOME_STORE -> REMOTE_STORE
 *       The home socket dirties the line first, so the remote RFO is served
 *       by a cache-to-cache FORWARD -- the one construction on this part that
 *       allocates a HitMe entry (doc/closed_issues/hitme_remote_m_oracle
 *       sections 3, 3b). The two stores use DIFFERENT patterns so a read-back
 *       can tell a stale forward of the pre-store copy from the real value.
 *   clean_e       = FLUSH -> SOURCE_LOAD
 *       The source core is the sole cacher, so the load lands in E, not M.
 *       E is a HARD requirement wherever the point is cache-to-cache
 *       forwarding without memory traffic: a dirty M forward can carry a
 *       writeback with it, which puts the memory controller back in the path.
 *
 * THE FLUSH IS PART OF THE CONSTRUCTION, NOT A CLEANUP. It runs BEFORE the
 * first store, to normalise whatever the previous use left. A flush AFTER
 * construction is a different act entirely -- it deallocates the directory
 * and HitMe state the build just made -- and none of these functions do it.
 *
 * Each function PINS the calling thread to the core it names for that step
 * and leaves it pinned to the LAST one, matching ls_build_shared(). All are
 * host-only: no traffic generator, no BAR.
 */
typedef enum { LS_M_DRAM = 0, LS_M_FWD = 1 } ls_m_mode_t;

/* The pure op-sequence PLAN each build drives, so a test can pin the order
 * without a second socket. ls_plan_* writes at most @max steps and returns
 * the number written, or -1 when @max is too small -- never a truncated
 * sequence, because a silently dropped build step turns a broken
 * construction into a plausible negative result. */
typedef enum {
    LS_OP_FLUSH = 0,      /* CLFLUSH + MFENCE, from the calling core        */
    LS_OP_HOME_STORE,     /* store pre[] from the HOME-socket core          */
    LS_OP_REMOTE_STORE,   /* store m[]   from the REMOTE-socket core        */
    LS_OP_SOURCE_LOAD     /* cacheable load from the SOURCE core            */
} ls_op_t;

int ls_plan_remote_m(ls_m_mode_t mode, ls_op_t *out, int max);
int ls_plan_clean_e(ls_op_t *out, int max);
const char *ls_op_name(ls_op_t op);

/* FLUSH every line of @w[0..n-1] from the calling core, then MFENCE. */
void ls_flush_batch(volatile uint64_t *const *w, size_t n);

/* The `fwd` pre-store leg on its own: pin @home_cpu, store @pre[i] into
 * @w[i], MFENCE. Exported because cacheline_state_latency drives this leg and
 * then continues with its own permuted seed loop. Returns 0, or -1 if the pin
 * failed (the build is then incomplete -- do not measure). */
int ls_m_pre_store_batch(int home_cpu, volatile uint64_t *const *w,
                         const uint64_t *pre, size_t n);

/* The whole remote-M build. @pre may be NULL for LS_M_DRAM. */
int ls_remote_m_batch(ls_m_mode_t mode, int home_cpu, int remote_cpu,
                      int flush_first, volatile uint64_t *const *w,
                      const uint64_t *pre, const uint64_t *m, size_t n);

/* The clean-E rearm: optional flush, then a cacheable load of every line from
 * @src_cpu. Sums into ls_evict_sink so the loads cannot be optimised away. */
int ls_clean_e_batch(int src_cpu, int flush_first,
                     volatile uint64_t *const *w, size_t n);

/* The post-thrash settle spin, exported for callers that thrash on their own
 * (cacheline_state_latency's --cha-bucket path). */
void ls_settle_us(unsigned us);

/* Anti-DCE sink for the construction reads. Public because callers that do
 * their own co-sharer reads (the PMON replay) add into it too. */
extern volatile uint64_t ls_evict_sink;

#endif /* COHERENCE_LINE_STATE_H */
