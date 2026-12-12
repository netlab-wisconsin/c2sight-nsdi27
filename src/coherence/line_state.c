/**
 * File: src/coherence/line_state.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of line_state.h. Every function body below is MOVED
 *   VERBATIM from cacheline_state_latency's host_arm.c (2026-08-09), with
 *   exactly one mechanical substitution: reads of the experiment's cfg_t
 *   (node_cpu / node_cosharer / node_numa / target_hdm_for / thrash_mb /
 *   s_construct) became reads of the explicit ls_cfg_t. The construction
 *   comments moved with the code — they are part of the measurement.
 *
 *   Verified against the pre-extraction binary: --help and both --dry-run
 *   outputs byte-identical; the hardware anchor corners and the
 *   line_state_test discriminators are the behavioural proof (see
 *   tests/smoke/line_state_test.c and doc/testing.md Tier 3a).
 */

#include <errno.h>
#include <immintrin.h>
#include <numa.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "coherence/line_state.h"
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"

#define LS_LINE 64u

volatile uint64_t ls_evict_sink = 0;

static volatile uint64_t *ls_word(void *base, int line)
{ return (volatile uint64_t *)((char *)base + (size_t)line * LS_LINE); }

/* Identical to the historical local pin_cpu: report and return, never abort —
 * the construction then runs incomplete, which the discriminator test is
 * there to catch. */
static int ls_pin(int cpu){
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu,&s);
    if (sched_setaffinity(0,sizeof(s),&s)!=0){ fprintf(stderr,"sched_setaffinity(cpu=%d): %s\n",cpu,strerror(errno)); return -1; }
    return 0;
}

/* The I build, three ways.  PLAIN is the historical one and stays the default
 * everywhere; the other two exist because PLAIN does not control the HOME's
 * in-memory directory, and one experiment needs it to.
 *
 * A CLFLUSH of a line this core does not hold, or holds CLEAN, has nothing to
 * write back -- so it reaches the home with no directory update, and whatever
 * the physical frame's directory bits already said survives.  Measured
 * 2026-09-04 (d2c_return_path, log/d2c_return_path/): a bucket built the PLAIN
 * way on node-1 memory reads DIR_LOOKUP.SNP ~0.85/op with `--start-node` on
 * EITHER socket -- the directory says A in both arms, so `--start-node` is not
 * the directory lever it looks like.  A sustained read-then-flush stream over
 * the same node's DRAM (bin/imc_cas_corner host_sfmiss) reads NO_SNP 0.79/op on
 * the same host, which is what says the state is buildable at all.
 *
 *   LS_I_PLAIN  clflush only.  Historical, unchanged, still the default.
 *   LS_I_READ   a cacheable LOAD from the seeding core, then clflush.  The last
 *               home transaction is a read by THIS socket, so the directory
 *               ends up describing this socket: local seeding core -> I,
 *               remote seeding core -> A.  That makes the seeding SOCKET the
 *               directory lever the caller wanted.
 *   LS_I_WRITE  a STORE of @value, then clflush -- a dirty writeback, the one
 *               eviction that certainly carries a directory update.  @value
 *               must be the pattern the page already holds, or the caller's
 *               read-back check turns into a value mismatch.
 *
 * Both non-PLAIN modes end with the line invalid everywhere, exactly like
 * PLAIN: they change what the HOME believes, not who holds the line. */
void ls_seed_line_i(volatile uint64_t *w, int mode, uint64_t value){
    host_op_result_t r;
    /* PLAIN stays byte-identical to the historical build -- clflush then one
     * fence, no leading fence -- so adding this switch cannot move a single
     * corner that was measured before 2026-09-04. */
    if (mode == LS_I_READ)      { host_load_cacheable(w, &r);        _mm_mfence(); }
    else if (mode == LS_I_WRITE){ host_store_cacheable(w, value, &r); _mm_mfence(); }
    _mm_clflush((const void*)w); _mm_mfence();
}

void ls_seed_line(volatile uint64_t *w, state_e st, uint64_t m_value){
    ls_seed_line_mode(w, st, m_value, LS_I_PLAIN, 0);
}

void ls_seed_line_mode(volatile uint64_t *w, state_e st, uint64_t m_value,
                       int i_mode, uint64_t i_value){
    host_op_result_t r;
    switch (st){
        case ST_I:  ls_seed_line_i(w, i_mode, i_value);          break;
        case ST_SE:
        case ST_S:
        case ST_SD:
        case ST_E:  host_load_cacheable(w,&r);                   break; /* load -> E (sole) or S/E */
        case ST_M:  host_store_cacheable(w,m_value,&r);          break; /* -> M */
    }
}

/* Host S construction. The host socket has just loaded the lines (sole cacher
 * -> E). Bring the DEVICE in as a transient co-sharer (RdShared downgrades the
 * host's E->S), then remove the device coherently with a single-line flush
 * (CleanEvictNoData for an S line). Leaves each line held ONLY by the host
 * socket, in Shared, with a consistent directory. The device is the only actor
 * that can self-evict a line cleanly, so it -- never another host socket -- is
 * the disposable co-sharer. Lines are 0..n-1 (fill_order permutes that set), so
 * a consecutive RdShared/flush over n lines covers them in any sweep order. */
static void ls_shared_device(const ls_cfg_t *k, uint64_t phys, int n){
    tgen_status_t st; int th=k->target_hdm;
    tgen_run_read(k->tgen,phys,(uint32_t)n,LS_LINE,TGEN_HINT_RD_SHARED,th,&st); /* host E->S, dev S */
    for (int i=0;i<n;i++)                                                        /* dev drops S */
        tgen_ext_flush_line(k->tgen,phys+(uint64_t)i*LS_LINE,th,&st);
    _mm_mfence();
}

/* Sd construction: same downgrade as ls_shared_device, but the device KEEPS
 * its Shared copy (no flush). Leaves TWO sharers: the keeper socket and the
 * device DCOH, both in S. */
void ls_share_with_dev(const ls_cfg_t *k, uint64_t phys, int nlines){
    tgen_status_t st;
    tgen_run_read(k->tgen,phys,(uint32_t)nlines,LS_LINE,TGEN_HINT_RD_SHARED,k->target_hdm,&st);
    _mm_mfence();
}

/* ── device-free host-S construction (--s-construct evict) ───────────────────
 * Per-socket LLC-thrash buffers, allocated lazily and kept for the run. */
static char  *g_thrash[2]   = { NULL, NULL };
static size_t g_thrash_bytes = 0;
static char *ensure_thrash(int node, size_t bytes){
    if (node<0 || node>1) return NULL;
    if (g_thrash[node] && g_thrash_bytes>=bytes) return g_thrash[node];
    char *b = numa_alloc_onnode(bytes, node);
    if (!b) return NULL;
    madvise(b,bytes,MADV_NOHUGEPAGE);
    memset(b,0x3C,bytes); mlock(b,bytes);   /* fault in + pin */
    g_thrash[node]=b; g_thrash_bytes=bytes;
    return b;
}

/* The keeper host socket already holds the lines E (seed phase). Bring the
 * OTHER host socket in as the co-sharer (its load downgrades the keeper E->S;
 * both now S), then DROP the co-sharer's copy by cache replacement: stream a
 * buffer larger than the 60 MB LLC on the co-sharer core, evicting the line
 * from its L2 AND the socket LLC (an L2-only thrash leaves it in LLC — measured
 * in host_s_evict_probe). clflush cannot be used: it is a GLOBAL flush that
 * would drop the keeper too. Leaves the keeper holding S alone with NO device
 * involvement, so the S0/S1 construction is socket-symmetric — the control for
 * the device-on-socket-1 home asymmetry (host_s_read_home_asymmetry.md). */
static void ls_shared_evict(const ls_cfg_t *k, void *base, int n){
    if (ls_pin(k->disp_cpu)!=0) return;
    uint64_t s=0;
    for (int i=0;i<n;i++) s += *ls_word(base,i);   /* keeper E->S, disposable S */
    _mm_mfence();
    size_t tb = (size_t)(k->thrash_mb>0?k->thrash_mb:64)*1024*1024;
    char *th = ensure_thrash(k->disp_node, tb);
    if (th) for (size_t o=0;o<tb;o+=LS_LINE) s += *(volatile uint64_t*)(th+o); /* drop co-sharer */
    ls_evict_sink += s; _mm_mfence();
}

/* Device-free SAME-socket host-S (the two_core build, DEFAULT). The keeper
 * socket already holds the lines E (seed phase, keeper = the first toucher).
 * Bring a SECOND core on the SAME socket in as a clean co-sharer: its load
 * downgrades the keeper E->S and joins as the 2nd sharer (one copy F = the
 * keeper, one S). Both kept — no device, no eviction. The forwarder and both
 * sharers live on one socket, so the S0 and S1 builds are mirror-symmetric:
 * verified to collapse the host_s_read_home_asymmetry Δ35->Δ1, and to be
 * genuine S not E (keeper store ~97 ns vs 23 ns silent E->M;
 * host_s_build_state_probe / log/host_s_2core_verify). Unlike `evict`, no LLC
 * thrash — so it is both cleaner and far cheaper per construction. */
static void ls_shared_2core(const ls_cfg_t *k, void *base, int n){
    if (ls_pin(k->cosharer_cpu)!=0) return;
    uint64_t s=0;
    for (int i=0;i<n;i++) s += *ls_word(base,i);   /* keeper E->S (F), co-sharer S */
    ls_evict_sink += s; _mm_mfence();
    ls_pin(k->keeper_cpu);   /* restore: caller pins the op cpu next */
}

/* `mature` build (--s-construct mature): a SETTLED host-S — keeper in S,
 * home dir=S in ECC, and NO HitMe dir-cache entry — so the measured op reads
 * the real in-memory directory, not a young-S construction shortcut. Two rounds
 * of (home-socket co-sharer read + linear thrash):
 *   round 1: keeper is E -> home must snoop-FORWARD -> keeper E->S, dir A->S,
 *            and the forward ALLOCATES a HitMe entry (event_05 rule). thrash
 *            drops the co-sharer's fresh S copy (silent, keeps the keeper).
 *   round 2: keeper is now clean-S -> a new home reader is served from DRAM, NO
 *            forward -> no HitMe re-alloc, and this home touch DEALLOCATES the
 *            round-1 entry. thrash drops the co-sharer copy again.
 * End state: keeper=S alone, dir=S, HitMe dead — CONFIRMED (20260724 runs:
 * dir_update_ha 1.03->0.09, hitme_hit 1.06->0.11, device read DRAM-served
 * m2m_rd~1). Settled-S device read ~451-456 ns vs young-S two_core 571 (the
 * delta is the young dir A->S write + a 2nd sharer's snoop, both absent
 * once settled). NOTE the disposable co-sharer socket IS the home for these
 * corners, so the thrash lands on the home socket and CONTAMINATES the
 * home-side PMON window (m2m_rd residue, llc/sf churn) — inherent to any
 * thrash-on-home build. Use mature for the LATENCY and the dir-write-gone
 * proof; use two_core (young-S caveat subtracted) for clean home PMON. A
 * bit-reversal SCATTER walk was tried (defeats the LLC stream detector so the
 * copy truly leaves LLC) but did NOT change the latency (451->451, so the
 * copy was never hit — DRAM-served) and made the contamination far worse
 * (llc_s 34/op vs 1.8), so linear is kept. */
static void ls_shared_mature(const ls_cfg_t *k, void *base, int n){
    size_t tb = (size_t)(k->thrash_mb>0?k->thrash_mb:64)*1024*1024;
    for (int round=0; round<2; round++){
        if (ls_pin(k->disp_cpu)!=0) return;
        uint64_t s=0;
        for (int i=0;i<n;i++) s += *ls_word(base,i);   /* home-socket read: settle dir / kill HitMe */
        _mm_mfence();
        char *th = ensure_thrash(k->disp_node, tb);
        if (th) for (size_t o=0;o<tb;o+=LS_LINE) s += *(volatile uint64_t*)(th+o);
        ls_evict_sink += s; _mm_mfence();
    }
    ls_pin(k->keeper_cpu);   /* restore: caller pins the op cpu next */
}

/* Post-construction settle for the thrash-based builds (evict/mature): the
 * thrash leaves the uncore draining (SF back-invalidations, WPQ) for a while.
 * Let that finish while the PMON counters are still frozen — otherwise the
 * WORK window inherits the tail and the WORK-IDLE net is polluted (seen in the
 * 20260724 evict control: llc/sf/tor figures 3-10x, DRAM counters +-1/op). */
void ls_settle_us(unsigned us){
    double tpns = host_timer_tsc_per_ns();
    uint64_t budget = (uint64_t)((double)us * 1000.0 * (tpns>0?tpns:2.0));
    uint64_t t0 = host_tsc_begin();
    while (host_tsc_end(t0) < budget) _mm_pause();
}

/* host-S dispatcher: 0=device-assisted, 1=device-free cross-socket evict,
 * 2=device-free same-socket two_core (default), 3=mature (evict+HitMe kill). */
void ls_build_shared(int mode, const ls_cfg_t *k,
                     void *base, uint64_t phys, int nlines){
    if      (mode==LS_S_EVICT)    ls_shared_evict(k,base,nlines);
    else if (mode==LS_S_TWO_CORE) ls_shared_2core(k,base,nlines);
    else if (mode==LS_S_MATURE)   ls_shared_mature(k,base,nlines);
    else                          ls_shared_device(k,phys,nlines);
    if (mode==LS_S_EVICT || mode==LS_S_MATURE) ls_settle_us(1000);
}

/* ---- BATCH construction over a line LIST ---------------------------------
 * See include/coherence/line_state.h for what each build leaves behind and
 * why the flush is at the FRONT. Extracted for
 * doc/specs/2026-08-28-osb-upi-bwlat-ds.zh.md Task 2; the `fwd` pre-store leg
 * is the loop that used to live inside cacheline_state_latency's
 * host_arm.c::run_one_test. */

const char *ls_op_name(ls_op_t op)
{
    switch (op) {
        case LS_OP_FLUSH:        return "FLUSH";
        case LS_OP_HOME_STORE:   return "HOME_STORE";
        case LS_OP_REMOTE_STORE: return "REMOTE_STORE";
        case LS_OP_SOURCE_LOAD:  return "SOURCE_LOAD";
    }
    return "?";
}

int ls_plan_remote_m(ls_m_mode_t mode, ls_op_t *out, int max)
{
    ls_op_t seq[3];
    int n = 0;
    seq[n++] = LS_OP_FLUSH;
    if (mode == LS_M_FWD) seq[n++] = LS_OP_HOME_STORE;
    seq[n++] = LS_OP_REMOTE_STORE;
    if (!out || max < n) return -1;
    for (int i = 0; i < n; i++) out[i] = seq[i];
    return n;
}

int ls_plan_clean_e(ls_op_t *out, int max)
{
    if (!out || max < 2) return -1;
    out[0] = LS_OP_FLUSH;
    out[1] = LS_OP_SOURCE_LOAD;
    return 2;
}

void ls_flush_batch(volatile uint64_t *const *w, size_t n)
{
    if (!w) return;
    for (size_t i = 0; i < n; i++)
        if (w[i]) _mm_clflush((const void *)w[i]);
    _mm_mfence();
}

int ls_m_pre_store_batch(int home_cpu, volatile uint64_t *const *w,
                         const uint64_t *pre, size_t n)
{
    if (!w || !pre) return -1;
    if (ls_pin(home_cpu) != 0) return -1;
    host_op_result_t r;
    for (size_t i = 0; i < n; i++)
        if (w[i]) host_store_cacheable(w[i], pre[i], &r);
    _mm_mfence();
    return 0;
}

int ls_remote_m_batch(ls_m_mode_t mode, int home_cpu, int remote_cpu,
                      int flush_first, volatile uint64_t *const *w,
                      const uint64_t *pre, const uint64_t *m, size_t n)
{
    if (!w || !m) return -1;
    if (mode == LS_M_FWD && !pre) return -1;

    /* The plan is the contract; driving it from ls_plan_remote_m() is what
     * keeps the pure test and the hardware path from describing two different
     * constructions. */
    ls_op_t seq[3];
    int nops = ls_plan_remote_m(mode, seq, 3);
    if (nops < 0) return -1;

    host_op_result_t r;
    for (int s = 0; s < nops; s++) {
        switch (seq[s]) {
        case LS_OP_FLUSH:
            if (!flush_first) break;
            ls_flush_batch(w, n);
            break;
        case LS_OP_HOME_STORE:
            if (ls_m_pre_store_batch(home_cpu, w, pre, n) != 0) return -1;
            break;
        case LS_OP_REMOTE_STORE:
            if (ls_pin(remote_cpu) != 0) return -1;
            for (size_t i = 0; i < n; i++)
                if (w[i]) host_store_cacheable(w[i], m[i], &r);
            _mm_mfence();
            break;
        case LS_OP_SOURCE_LOAD:
            return -1;                      /* not in this plan */
        }
    }
    return 0;
}

int ls_clean_e_batch(int src_cpu, int flush_first,
                     volatile uint64_t *const *w, size_t n)
{
    if (!w) return -1;
    ls_op_t seq[2];
    if (ls_plan_clean_e(seq, 2) < 0) return -1;

    host_op_result_t r;
    uint64_t sink = 0;
    for (int s = 0; s < 2; s++) {
        switch (seq[s]) {
        case LS_OP_FLUSH:
            if (!flush_first) break;
            ls_flush_batch(w, n);
            break;
        case LS_OP_SOURCE_LOAD:
            if (ls_pin(src_cpu) != 0) return -1;
            for (size_t i = 0; i < n; i++)
                if (w[i]) { host_load_cacheable(w[i], &r); sink += r.value_observed; }
            _mm_mfence();
            break;
        default:
            return -1;
        }
    }
    ls_evict_sink += sink;
    return 0;
}
