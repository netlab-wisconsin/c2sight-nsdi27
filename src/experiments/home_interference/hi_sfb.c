/**
 * File: src/experiments/home_interference/hi_sfb.c
 * Author: Peichen Guo
 * Description:
 *   The ldir_sf_busy vocabulary, cell plan and gate predicates.  Contract and
 *   rationale: hi_sfb.h.  Design spec:
 *   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md.
 *
 *   PURE: no hardware, no allocation, no globals but the name tables.
 */

#include <stdio.h>
#include <string.h>

#include "hi_sfb.h"

const char *const HI_SFB_SF_NAMES[HI_SFB_NSF]           = { "fwd", "alloc" };
const char *const HI_SFB_OWN_NAMES[HI_SFB_NOWN]         = { "host", "dev",
                                                            "mix" };
const char *const HI_SFB_SITE_NAMES[HI_SFB_NSITE]       = { "home", "xsock" };
const char *const HI_SFB_HINT_NAMES[HI_SFB_NHINT]       = { "RdOwn",
                                                            "RdShared" };
const char *const HI_SFB_REL_NAMES[HI_SFB_NREL]         = { "diff", "same",
                                                            "same_set" };
const char *const HI_SFB_RELEASE_NAMES[HI_SFB_NRELEASE] = { "victim", "flush",
                                                            "cleanevict",
                                                            "assoc",
                                                            "pinfit" };

static int name_parse(const char *s, const char *const *tab, int n)
{
    if (!s) return -1;
    for (int i = 0; i < n; i++)
        if (tab[i] && !strcmp(s, tab[i])) return i;
    return -1;
}

int hi_sfb_sf_parse(const char *s)
{
    return name_parse(s, HI_SFB_SF_NAMES, HI_SFB_NSF);
}
int hi_sfb_own_parse(const char *s)
{
    return name_parse(s, HI_SFB_OWN_NAMES, HI_SFB_NOWN);
}
int hi_sfb_site_parse(const char *s)
{
    return name_parse(s, HI_SFB_SITE_NAMES, HI_SFB_NSITE);
}
int hi_sfb_hint_parse(const char *s)
{
    return name_parse(s, HI_SFB_HINT_NAMES, HI_SFB_NHINT);
}

int hi_sfb_owner_v1_parse(const char *s, hi_sfb_own_t *own, hi_sfb_site_t *site)
{
    if (!s || !own || !site) return -1;
    if (!strcmp(s, "home"))  { *own = HI_SFB_OWN_HOST; *site = HI_SFB_SITE_HOME;  return 0; }
    if (!strcmp(s, "xsock")) { *own = HI_SFB_OWN_HOST; *site = HI_SFB_SITE_XSOCK; return 0; }
    if (!strcmp(s, "dev"))   { *own = HI_SFB_OWN_DEV;  *site = HI_SFB_SITE_HOME;  return 0; }
    return -1;
}
int hi_sfb_rel_parse(const char *s)
{
    return name_parse(s, HI_SFB_REL_NAMES, HI_SFB_NREL);
}
int hi_sfb_release_parse(const char *s)
{
    return name_parse(s, HI_SFB_RELEASE_NAMES, HI_SFB_NRELEASE);
}

const char *const HI_SFB_MIX_ARM_NAMES[HI_SFB_NARMS] = { "host_only",
                                                         "resident",
                                                         "nonres" };
int hi_sfb_mix_arm_parse(const char *s)
{
    return name_parse(s, HI_SFB_MIX_ARM_NAMES, HI_SFB_NARMS);
}

int hi_sfb_combo_ok(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_site_t site,
                    hi_sfb_rel_t rel, int home_is_ls, const char **why)
{
    if (why) *why = NULL;
    if (sf < 0 || sf >= HI_SFB_NSF || own < 0 || own >= HI_SFB_NOWN
        || site < 0 || site >= HI_SFB_NSITE
        || rel < 0 || rel >= HI_SFB_NREL) {
        if (why) *why = "not a cell of the matrix";
        return 0;
    }
    /* THE MIXTURE VALUE'S THREE PRUNING RULES (mixture-line ds §4.0, §10
     * item 6).  Each is the same mechanism as `dev`'s, plus one that is the
     * line's own definition. */
    if (own == HI_SFB_OWN_MIX) {
        if (sf != HI_SFB_SF_ALLOC) {
            if (why) *why = "a `fwd` pressure allocates nothing, so neither "
                            "half has a victim and their mixture is additive "
                            "by construction -- there is nothing to price "
                            "(mixture-line ds §4.0)";
            return 0;
        }
        if (site != HI_SFB_SITE_HOME) {
            if (why) *why = "the mixture's device half sits on one link and "
                            "has no socket to move to, so press_site names "
                            "only half of this pressure";
            return 0;
        }
        if (!home_is_ls) {
            if (why) *why = "the device is not tracked in an RS-home CHA's "
                            "snoop filter, so on this row the two halves "
                            "cannot own entries in one set and the line is "
                            "not a mixture (ds §3.4 rule 2)";
            return 0;
        }
        if (rel == HI_SFB_REL_SAME_SET) {
            if (why) *why = "ds §12's band sizes are not settled for the host "
                            "rows either; run diff / same first";
            return 0;
        }
        return 1;
    }
    if (own == HI_SFB_OWN_DEV && site == HI_SFB_SITE_XSOCK) {
        if (why) *why = "press_site names where a HOST requester sits; the "
                        "device has one link and no socket to move to";
        return 0;
    }
    if (own == HI_SFB_OWN_DEV && !home_is_ls) {
        if (why) *why = "the device is not tracked in an RS-home CHA's snoop "
                        "filter (only in the in-memory directory), so a device "
                        "pressure on this row would be the xsock path control "
                        "twice (ds §3.4 rule 2)";
        return 0;
    }
    if (site == HI_SFB_SITE_XSOCK && sf == HI_SFB_SF_ALLOC
        && rel == HI_SFB_REL_SAME_SET) {
        if (why) *why = "a remote requester's copy is recorded in the "
                        "in-memory directory, not in CHA X's snoop filter, so "
                        "\"the probe's own SF sets\" names nothing";
        return 0;
    }
    return 1;
}

int hi_sfb_release_for(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_rel_t rel,
                       int requested)
{
    if (sf != HI_SFB_SF_ALLOC) return -1;    /* fwd allocates nothing */
    /* THE MIXTURE LINE'S RELEASE COLUMN IS THE HOST HALF'S (mixture-line ds
     * §7).  Its device half releases by the DCOH's CleanEvict and its host
     * half by a capacity victim, and one column cannot say both; ds §7 picks
     * the host half and makes the device half's `cleanevict` implied by
     * owner = mix, with the caption saying so.  Nothing may be requested here
     * but that -- `cleanevict` from a 16-core cold-read pool names nothing,
     * and `pinfit` / `assoc` belong to other experiments' constructions. */
    if (own == HI_SFB_OWN_MIX) {
        if (rel == HI_SFB_REL_SAME_SET) return -1;
        if (requested >= 0 && requested != HI_SFB_REL_BY_VICTIM) return -1;
        return HI_SFB_REL_BY_VICTIM;
    }
    if (own == HI_SFB_OWN_DEV) {
        /* Same bounded-footprint rule as below, but the device's bound is the
         * DCOH's own CleanEvict -- it cannot CLFLUSH. */
        if (rel == HI_SFB_REL_SAME_SET) return HI_SFB_REL_BY_CLEANEVICT;
        /* v2's default is the CAPACITY VICTIM (ds §3.4): that is the cell the
         * victim_owner axis is made of.  `cleanevict` is still reachable, and
         * is the control row, but only when asked for by name.  `assoc` is
         * dcoh_set_assoc's, and is likewise BY NAME ONLY -- it claims no
         * release, so nothing may default into it. */
        if (requested == HI_SFB_REL_BY_VICTIM
            || requested == HI_SFB_REL_BY_CLEANEVICT
            || requested == HI_SFB_REL_BY_ASSOC
            || requested == HI_SFB_REL_BY_PINFIT) return requested;
        return HI_SFB_REL_BY_VICTIM;
    }
    /* ds §12 constraint 3: inside the probe's own sets an `alloc` must have a
     * BOUNDED footprint or the cell turns into an eviction experiment. */
    if (rel == HI_SFB_REL_SAME_SET) return HI_SFB_REL_BY_FLUSH;
    /* v2.6 F1 (ablation ds §2.1): `flush` is also the VICTIM CONTROL on the
     * ordinary relations -- the same 16 cores, the same arena, the same
     * GiB/s, with each line CLFLUSHed after it is read so the set never
     * fills and no capacity victim is ever taken.  BY NAME ONLY, and the
     * default below is untouched: a pool that silently stopped evicting
     * would turn every alloc line into a different experiment wearing the
     * same CSV columns. */
    if (requested == HI_SFB_REL_BY_FLUSH) return HI_SFB_REL_BY_FLUSH;
    return HI_SFB_REL_BY_VICTIM;
}

unsigned hi_sfb_press_qmask(hi_sfb_sf_t sf, hi_sfb_own_t own,
                            hi_sfb_site_t site)
{
    if (sf < 0 || sf >= HI_SFB_NSF || own < 0 || own >= HI_SFB_NOWN
        || site < 0 || site >= HI_SFB_NSITE) return 0;

    /* The requester the axis MOVES.  For `alloc` it is the cold-read pool (or
     * port 0) and it is the only requester there is; for `fwd` it is the
     * pair-holder, and the consumer stays on the home socket. */
    /* THE MIXTURE ARRIVES ON TWO QUEUES AT ONCE, and unlike `fwd`'s pair
     * they are two different GENERATORS rather than two legs of one round
     * trip: the 16-core cold-read pool on CHA X's own IRQ, port 0 on PRQ.
     * Both bits are set, and hi_sfb_witness_q() below is where that stops
     * being enough -- see its own note. */
    if (own == HI_SFB_OWN_MIX)
        return HI_SFB_QBIT(HI_SFB_Q_IRQ) | HI_SFB_QBIT(HI_SFB_Q_PRQ);

    unsigned moved = own == HI_SFB_OWN_DEV        ? HI_SFB_QBIT(HI_SFB_Q_PRQ)
                   : site == HI_SFB_SITE_XSOCK    ? HI_SFB_QBIT(HI_SFB_Q_RRQ)
                                                  : HI_SFB_QBIT(HI_SFB_Q_IRQ);
    if (sf == HI_SFB_SF_ALLOC) return moved;

    /* `fwd` WITH A HOST REQUESTER IS A PAIR, and both halves of the round trip
     * ARE the pressure: the consumer's read and the pair-holder's re-write are
     * two requests at CHA X, and either can witness the generator.  The
     * consumer is on the home socket whatever the holder does, so IRQ is
     * always in the mask and a straddling pair can be witnessed from either
     * side.
     *
     * `fwd.dev` IS NOT A PAIR, and that is why it does not get the same
     * treatment.  Its second party is a PRESSURE HOLDER (ds §3.3) -- the ring
     * holder's contract, one pool over -- not a co-requester: it exists to put
     * the arena in M so the device's read HITS, exactly as the ring's holder
     * exists for the probe, and nobody counts the ring holder as the probe.
     * The pressure is port 0's reads, on PRQ alone.  ds §5.2 states the
     * consequence directly: on `sfb_intraC`, where the probe is a host core on
     * IRQ, EVERY device line takes a fifth pass. */
    if (own == HI_SFB_OWN_DEV) return moved;
    return moved | HI_SFB_QBIT(HI_SFB_Q_IRQ);
}

int hi_sfb_witness_q(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_site_t site,
                     hi_sfb_q_t probe_q)
{
    if (probe_q < 0 || probe_q >= HI_SFB_NQ) return -1;
    unsigned m = hi_sfb_press_qmask(sf, own, site);
    if (m == 0) return -1;                       /* not a cell -- nothing to do */

    /* THE MIXTURE DOES NOT TAKE THE SHORT CUT BELOW, and this is the one
     * place the two-generator line differs from everything else in the file.
     * The rule "the probe's queue is in the mask, so pass 1 is a sufficient
     * witness" holds when the mask's other bit is the SAME generator seen
     * from its other end -- a `fwd` pair's read and re-write are one round
     * trip and either one witnesses it.  Here the two bits are two
     * INDEPENDENT streams: pass 1 on IRQ sees the host pool and is blind to
     * every device op, so accepting it as the witness would leave the device
     * half of the mixture with no CHA-side counter at all -- and G-M4, the
     * gate that says the device really is inserting and CleanEvicting, is
     * read from exactly that counter (ds §5.1, §5.2).
     *
     * So the mixture always asks for the queue the probe is NOT on. */
    if (own == HI_SFB_OWN_MIX)
        return probe_q == HI_SFB_Q_PRQ ? HI_SFB_Q_IRQ : HI_SFB_Q_PRQ;

    if (m & HI_SFB_QBIT(probe_q)) return -1;     /* pass 1 already witnesses it  */

    /* One queue left to choose from, and when `fwd` straddles two the probe's
     * own queue was one of them, so the branch above already returned.  Take
     * the lowest set bit: the mask is a single bit here by construction. */
    for (int q = 0; q < HI_SFB_NQ; q++)
        if (m & HI_SFB_QBIT(q)) return q;
    return -1;
}

int hi_sfb_pass34_here(int rung_idx, int nrungs)
{
    if (nrungs <= 0) return 0;
    if (rung_idx == 0 || rung_idx == nrungs - 1) return 1;
    return rung_idx == nrungs / 2;
}

int hi_sfb_plan(const hi_sfb_plan_cfg_t *cfg, hi_sfb_cell_t *out, int max)
{
    if (!cfg || !out || max < 0) return -1;
    if (!cfg->rungs || cfg->nrungs < 1) return -1;
    if (!cfg->rels  || cfg->nrels  < 1) return -1;
    if (!cfg->passes || cfg->npasses < 1) return -1;
    if (cfg->reps < 1) return -1;

    /* NO ARMS IS ONE IMPLICIT ARM, so every line that predates the
     * mixture-resident axis expands byte for byte as it did: one pass through
     * the loop, HI_SFB_ARM_HOST_ONLY stamped on a field nobody reads. */
    const hi_sfb_mix_arm_t one = HI_SFB_ARM_HOST_ONLY;
    const hi_sfb_mix_arm_t *arms = cfg->narms > 0 ? cfg->arms : &one;
    int narms = cfg->narms > 0 ? cfg->narms : 1;
    if (cfg->narms > 0 && !cfg->arms) return -1;

    int n = 0;
    for (int r = 0; r < cfg->reps; r++)
        for (int u = 0; u < cfg->nrungs; u++)
            for (int a = 0; a < narms; a++)
            for (int p = 0; p < cfg->npasses; p++) {
                int pass = cfg->passes[p];
                if (cfg->pass34_ends_only && (pass == 3 || pass == 4)
                    && !hi_sfb_pass34_here(u, cfg->nrungs))
                    continue;
                for (int e = 0; e < cfg->nrels; e++) {
                    if (n >= max) return -1;
                    out[n].rep        = r;
                    out[n].cell_seq   = n;
                    out[n].rung_gib_s = cfg->rungs[u];
                    out[n].pmon_pass  = pass;
                    out[n].rel        = cfg->rels[e];
                    out[n].arm        = arms[a];
                    n++;
                }
            }
    return n;
}

int hi_sfb_gate_conc(double x_ins_per_s, double y_ins_per_s, double pool_per_s)
{
    if (pool_per_s <= 0.0) return 0;
    /* A LOWER BOUND on X: see HI_SFB_CONC_LO.  Above it the extra requests are
     * the generator's own shape -- a pair round trip is two CHA requests per
     * line (measured 1.91), an `alloc` read is one -- and pinning that would
     * fail the cells where the concentration worked.  The upper bound that
     * matters is on the CONTROL slice instead, where the answer is "almost
     * nothing" for every generator. */
    return x_ins_per_s >= HI_SFB_CONC_LO * pool_per_s
        && y_ins_per_s <= HI_SFB_ELSEWHERE_MAX * pool_per_s;
}

int hi_sfb_gate_conc_quiet(double other_ins_per_s, double pool_per_s)
{
    if (pool_per_s <= 0.0) return 0;
    return other_ins_per_s <= HI_SFB_ELSEWHERE_MAX * pool_per_s;
}

int hi_sfb_gate_diff(double x_ins_per_s, double y_ins_per_s,
                     double base_per_s, double pool_per_s)
{
    if (pool_per_s <= 0.0 || base_per_s <= 0.0) return 0;
    return hi_sfb_gate_diff_xquiet(x_ins_per_s, base_per_s)
        && y_ins_per_s >= HI_SFB_CONC_LO * pool_per_s;
}

int hi_sfb_gate_diff_xquiet(double x_ins_per_s, double base_per_s)
{
    if (base_per_s <= 0.0) return 1;   /* no baseline -> nothing to judge */
    return x_ins_per_s <= HI_SFB_DIFF_INS_MAX * base_per_s;
}

int hi_sfb_gate_self(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_site_t site,
                     double sf_evict_per_s, double sf_hit_per_ins,
                     double dir_update_per_ins)
{
    /* `fwd` proves itself the same way for either requester: the lookups must
     * be HITTING.  A device reader whose arena the pressure holder keeps M is
     * making CHA X's snoop filter do exactly what a host consumer's read does. */
    if (sf == HI_SFB_SF_FWD)
        return sf_hit_per_ins >= HI_SFB_SF_HIT_PER_INS_MIN;
    /* `alloc` proves itself differently depending on WHERE the entry lands.
     *   host/home  -- the entry is in CHA X's SF and leaves by a capacity
     *                 victim, so SF_EVICTION must move.
     *   host/xsock -- there is no SF entry at all; the witness is the
     *                 directory write the remote requester causes.
     *   dev        -- hi_sfb_gate_dev_self(), which needs numbers this
     *                 function is not given.  Failing here is deliberate.
     *   mix        -- half of it is that same device `alloc`, so the same
     *                 applies; the caller (home_interf_probe.c) branches on
     *                 `dev_press`, which is true for a mixture, and never
     *                 reaches here.  Named anyway, so that a future caller
     *                 that does reach it gets the deliberate failure and not
     *                 the host branch's answer about half the pressure. */
    if (own == HI_SFB_OWN_DEV || own == HI_SFB_OWN_MIX) return 0;
    if (site == HI_SFB_SITE_XSOCK)      return dir_update_per_ins > 0.0;
    return sf_evict_per_s > 0.0;
}

/* G9's release-aware form.  See the header: on a `flush` line the old gate is
 * not merely uninformative, it is BACKWARDS -- it passes exactly the runs the
 * construction failed on. */
int hi_sfb_gate_self_rel(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_site_t site,
                         int release, double sf_evict_per_s,
                         double sf_hit_per_ins, double dir_update_per_ins,
                         double sf_evict_ambient_per_s)
{
    if (sf == HI_SFB_SF_ALLOC && release == HI_SFB_REL_BY_FLUSH) {
        /* G-F1a (ablation ds §4).  The pool CLFLUSHes each line after reading
         * it, so its entries leave the snoop filter by the flush transaction
         * and the set never fills.  The witness is therefore that
         * SF_EVICTION does NOT move: at most twice the same run's own rung-0
         * ambient.  A flush line that evicts has not flushed, and G9's usual
         * `sf_evict_per_s > 0` would have called that a pass. */
        if (sf_evict_ambient_per_s <= 0.0) return 0;   /* no baseline, no verdict */
        return sf_evict_per_s <= HI_SFB_FLUSH_EVICT_AMBIENT_X * sf_evict_ambient_per_s;
    }
    return hi_sfb_gate_self(sf, own, site, sf_evict_per_s, sf_hit_per_ins,
                            dir_update_per_ins);
}

int hi_sfb_gate_dev_hist_one(const uint32_t *per_set, int nsets, long want)
{
    int touched = 0;
    if (!per_set || nsets <= 0 || want <= 0) return 0;
    for (int i = 0; i < nsets; i++) {
        if (per_set[i] == 0u) continue;
        touched++;
        if (touched > 1) return 0;           /* the family leaked out of the set */
        if ((long)per_set[i] != want) return 0;
    }
    return touched == 1;
}

int hi_sfb_gate_dev_hist(const uint32_t *per_set, int nsets, int min_lines)
{
    int touched = 0;
    if (!per_set || nsets <= 0 || min_lines <= 0) return 0;
    for (int i = 0; i < nsets; i++) {
        if (per_set[i] == 0u) continue;      /* a set the family never reaches */
        touched++;
        if (per_set[i] < (uint32_t)min_lines) return 0;
    }
    return touched > 0;
}

int hi_sfb_gate_dev_self(hi_sfb_release_t rel, int probe_shares_prq,
                         double ins_per_s, double evict_per_s,
                         double dev_ops_per_s)
{
    double ins_per_op, evict_per_op;

    /* `assoc` CLAIMS NOTHING, so there is nothing to disprove: ds §2 says
     * G14's two halves are RECORDED and not judged on that cell, because the
     * ratio they judge is what the experiment set out to measure. */
    if (rel == HI_SFB_REL_BY_ASSOC) return 1;

    if (!(dev_ops_per_s > 0.0)) return 0;    /* no denominator, no verdict */
    ins_per_op = ins_per_s / dev_ops_per_s;

    if (rel == HI_SFB_REL_BY_VICTIM) {
        double lo = probe_shares_prq ? HI_SFB_G14_VICTIM_INS_LO_SHARED
                                     : HI_SFB_G14_VICTIM_INS_LO;
        if (ins_per_op < lo || ins_per_op > HI_SFB_G14_VICTIM_INS_HI) return 0;
        /* Pass 4 is not run at every rung (ds §4.1), and the insert ratio on
         * its own already separates victim from cleanevict.  So an unknown
         * eviction rate leaves the first half standing rather than voiding a
         * cell for a counter that was never programmed. */
        if (evict_per_s == HI_SFB_G14_EVICT_UNKNOWN) return 1;
        if (evict_per_s < 0.0) return 0;
        evict_per_op = evict_per_s / dev_ops_per_s;
        return evict_per_op >= HI_SFB_G14_VICTIM_EVICT;
    }
    if (rel == HI_SFB_REL_BY_CLEANEVICT) {
        if (ins_per_op < HI_SFB_G14_CE_INS_LO
            || ins_per_op > HI_SFB_G14_CE_INS_HI) return 0;
        if (evict_per_s == HI_SFB_G14_EVICT_UNKNOWN) return 1;
        if (evict_per_s < 0.0) return 0;
        evict_per_op = evict_per_s / dev_ops_per_s;
        return evict_per_op < HI_SFB_G14_CE_EVICT;
    }
    return 0;                                /* flush is not a device release */
}

/* ---- v2.1's pin construction (ds §14.6) --------------------------------- */

int hi_sfb_gate_dev_hist_exact(const uint32_t *per_set, int nsets, int k_sets,
                               int n_per_set)
{
    int touched = 0;
    if (!per_set || nsets <= 0 || k_sets <= 0 || n_per_set <= 0) return 0;
    for (int i = 0; i < nsets; i++) {
        if (per_set[i] == 0u) continue;
        touched++;
        if ((int)per_set[i] != n_per_set) return 0;
    }
    return touched == k_sets;
}

int hi_sfb_gate_pin_hist(const uint32_t *per_set, int nsets, int k_sets,
                         int pin_ways)
{
    /* The same predicate as above with another name and another number, and
     * it is written twice on purpose rather than aliased: the two gates check
     * DIFFERENT lists against DIFFERENT constants, and a future change to one
     * (say, allowing the device family to under-fill a set) must not silently
     * become a change to the other. */
    int touched = 0;
    if (!per_set || nsets <= 0 || k_sets <= 0 || pin_ways <= 0) return 0;
    for (int i = 0; i < nsets; i++) {
        if (per_set[i] == 0u) continue;
        touched++;
        if ((int)per_set[i] != pin_ways) return 0;
    }
    return touched == k_sets;
}

int hi_sfb_gate_pinfit(double dev_ins_per_op, int probe_shares_prq)
{
    if (dev_ins_per_op < 0.0) return 0;      /* not measured, not a pass */
    return dev_ins_per_op < (probe_shares_prq ? HI_SFB_G16_INS_MAX_SHARED
                                              : HI_SFB_G16_INS_MAX);
}

int hi_sfb_pin_check(hi_sfb_release_t rel, int pin_ways, long arena_lines,
                     int band_k, char *why, size_t n)
{
#define PIN_NO(...) do { if (why && n) snprintf(why, n, __VA_ARGS__); \
                         return -1; } while (0)
    if (pin_ways < 0)
        PIN_NO("--pin-ways %d is negative", pin_ways);
    if (pin_ways == 0) {
        /* No pin pool.  The only thing to check is that nothing ASKED for the
         * pin construction's two releases without it: `pinfit` with no pin
         * pool is not a control, it is an ordinary device alloc mislabelled. */
        if (rel == HI_SFB_REL_BY_PINFIT)
            PIN_NO("--press-release pinfit is the PIN construction's twin "
                   "control and needs --pin-ways (ds §14.3); without a pin "
                   "pool it is an ordinary device alloc under another name");
        return 0;
    }
    if (rel != HI_SFB_REL_BY_VICTIM && rel != HI_SFB_REL_BY_PINFIT)
        PIN_NO("--pin-ways %d only goes with --press-release victim or pinfit "
               "(got %s).  A pin pool under any other label would put a second "
               "host RFO stream on CHA X that no column accounts for "
               "(ds §14.6)", pin_ways,
               (rel >= 0 && rel < HI_SFB_NRELEASE) ? HI_SFB_RELEASE_NAMES[rel]
                                                   : "none");
    if (band_k <= 0)
        PIN_NO("the pin construction needs --arena-band-k K > 0 (got %d): P is "
               "counted PER SET and there is no set to count in", band_k);
    if (arena_lines <= 0 || arena_lines % band_k != 0)
        PIN_NO("--arena-lines %ld is not a whole multiple of --arena-band-k %d, "
               "so N_dev = arena_lines / K is not an integer and the per-set "
               "arithmetic has no meaning", arena_lines, band_k);
    long n_dev = arena_lines / band_k;
    if (n_dev > HI_SFB_N_DEV_MAX)
        PIN_NO("N_dev = %ld lines per set is over the %d the DCOH is measured "
               "to hold of one host SF set (N* in [4,8), "
               "doc/opened_issues/dcoh_set_assoc/README.md).  Above it the "
               "device releases lines ITSELF and f_dev stops meaning what its "
               "name says -- use --arena-lines %ld",
               n_dev, HI_SFB_N_DEV_MAX, (long)HI_SFB_N_DEV_MAX * band_k);
    if (rel == HI_SFB_REL_BY_VICTIM && pin_ways + n_dev < HI_SFB_WAYS + 1)
        PIN_NO("--pin-ways %d plus N_dev %ld is %ld, which FITS in the %d ways "
               "of a set: the snoop filter never has to choose a victim, so "
               "this is the `pinfit` control and not a `victim` line.  Ask for "
               "%d ways (ds §14.3)", pin_ways, n_dev, pin_ways + n_dev,
               HI_SFB_WAYS, (int)(HI_SFB_WAYS + 1 - n_dev));
    if (rel == HI_SFB_REL_BY_PINFIT && pin_ways + n_dev > HI_SFB_WAYS)
        PIN_NO("--pin-ways %d plus N_dev %ld is %ld, OVER the %d ways of a "
               "set: the filter must victimise, so this is the `victim` line "
               "and not its twin control.  Ask for %d ways (ds §14.3)",
               pin_ways, n_dev, pin_ways + n_dev, HI_SFB_WAYS,
               (int)(HI_SFB_WAYS - n_dev));
    return 0;
#undef PIN_NO
}

/* ---- mixture_pressure (ds 2026-08-26 §5.3): G22 and G23 ------------------ */

int hi_sfb_gate_resident(double dev_ops_per_s)
{
    /* NOT MEASURED IS NOT A PASS.  A cell whose port-0 rate never came back
     * has no evidence either way, and every reader downstream of this gate
     * treats "resident" as established fact.  Fail closed, like G16. */
    if (!(dev_ops_per_s > 0.0)) return 0;
    return dev_ops_per_s >= HI_SFB_G22_OPS_MIN;
}

int hi_sfb_bucket_fold(const uint32_t *per_set, int nsets, uint32_t allow,
                       uint32_t *fold, int *nbucket, long *maxcount)
{
    if (!per_set || !fold || nsets <= 0) return -1;
    memset(fold, 0, (size_t)nsets * sizeof *fold);
    for (int s = 0; s < nsets; s++) {
        if (per_set[s] == 0u) continue;
        /* The bucket KEY is the set index with the bits the DCOH does not
         * index on cleared.  It is < nsets by construction (clearing bits
         * only shrinks it), so it indexes @fold directly and no packing --
         * a second encoding of where the set field sits -- is needed. */
        fold[(uint32_t)s & allow] += per_set[s];
    }
    int  nb = 0;
    long mx = 0;
    for (int b = 0; b < nsets; b++) {
        if (fold[b] == 0u) continue;
        nb++;
        if ((long)fold[b] > mx) mx = fold[b];
    }
    if (nbucket)  *nbucket  = nb;
    if (maxcount) *maxcount = mx;
    return 0;
}

int hi_sfb_gate_bucket(int nbucket, long maxcount, int k_buckets, int w_ways)
{
    if (k_buckets <= 0 || w_ways <= 0) return 0;
    if (nbucket != k_buckets) return 0;
    return maxcount > 0 && maxcount <= (long)w_ways;
}

/* ---- the MIXTURE line (mixture-line ds §4.1, §5.2) ---------------------- */

int hi_sfb_mix_dev_mops(double host_gib_s, double r, double *out)
{
    if (!out) return -1;
    if (!(r > 0.0) || !(r < 1.0)) return -1;
    if (host_gib_s < 0.0) return -1;
    /* The parked rung: both generators off, and 0 is the answer rather than a
     * special case for the caller to remember. */
    if (host_gib_s == 0.0) { *out = 0.0; return 0; }
    double bytes_host = host_gib_s * 1073741824.0;         /* 2^30            */
    double bytes_dev  = bytes_host * r / (1.0 - r);
    *out = bytes_dev / 64.0 / 1e6;
    return 0;
}

int hi_sfb_gate_mix_rate(double got, double want)
{
    if (want <= 0.0) return 1;               /* parked: nothing to deliver */
    if (!(got >= 0.0)) return 0;             /* NaN, or never measured     */
    double ratio = got / want;
    return ratio >= 1.0 - HI_SFB_MIX_RATE_TOL
        && ratio <= 1.0 + HI_SFB_MIX_RATE_TOL;
}

int hi_sfb_gate_mix_ratio(double bps_host, double bps_dev, double r_want,
                          double *r_out)
{
    if (r_out) *r_out = -1.0;
    if (!(bps_host >= 0.0) || !(bps_dev >= 0.0)) return 0;
    double total = bps_host + bps_dev;
    if (!(total > 0.0)) return 0;            /* no pressure is not a mixture */
    double r = bps_dev / total;
    if (r_out) *r_out = r;
    double d = r - r_want;
    if (d < 0.0) d = -d;
    return d <= HI_SFB_MIX_RATIO_TOL;
}

int hi_sfb_gate_mix_sets(const uint32_t *dev_hist, const uint32_t *host_hist,
                         int nsets, int *uncovered)
{
    if (uncovered) *uncovered = -1;
    if (!dev_hist || !host_hist || nsets <= 0) return 0;
    int touched = 0, bad = 0;
    for (int i = 0; i < nsets; i++) {
        if (dev_hist[i] == 0u) continue;
        touched++;
        if (host_hist[i] == 0u) bad++;
    }
    if (uncovered) *uncovered = bad;
    return touched > 0 && bad == 0;
}

/* ---- the MIXTURE-RESIDENT line (ds 2026-08-26-sfb-mixture-resident) ------ */

int hi_sfb_miss_frac(double t_op_ns, double t_hit_ns, double t_cold_ns,
                     double *out)
{
    if (!out) return -1;
    if (!(t_cold_ns > t_hit_ns) || !(t_hit_ns > 0.0)) return -1;
    if (!(t_op_ns > 0.0)) return -1;
    double m = (t_op_ns - t_hit_ns) / (t_cold_ns - t_hit_ns);
    if (m < 0.0) m = 0.0;
    if (m > 1.0) m = 1.0;
    *out = m;
    return 0;
}

int hi_sfb_f_dev_lb(double dev_miss_per_s, double sf_evict_per_s, double *out)
{
    if (!out) return -1;
    if (!(dev_miss_per_s >= 0.0) || !(sf_evict_per_s >= 0.0)) return -1;
    double tot = dev_miss_per_s + sf_evict_per_s;
    /* BOTH ZERO IS NOT A ZERO SHARE.  Nothing evicted anything, so "the
     * device's share of the victims" has no denominator -- the caller must
     * leave the column empty rather than write a 0 that reads as "the filter
     * chose, and never chose the device". */
    if (!(tot > 0.0)) return -1;
    *out = dev_miss_per_s / tot;
    return 0;
}

int hi_sfb_c_dev(double occ_arm, double occ_ref, double ins_per_s,
                 double dev_miss_per_s, double *out)
{
    if (!out) return -1;
    if (!(dev_miss_per_s > 0.0) || !(ins_per_s > 0.0)) return -1;
    if (!(occ_arm >= 0.0) || !(occ_ref >= 0.0)) return -1;
    *out = (occ_arm - occ_ref) * ins_per_s / dev_miss_per_s;
    return 0;
}

int hi_sfb_gate_mixres_host(double bps_arm, double bps_ref)
{
    /* NO REFERENCE IS NOT A FAILURE: the `host_only` arm is its own reference
     * and every arm collected before it has none yet. */
    if (!(bps_ref > 0.0)) return 1;
    if (!(bps_arm >= 0.0)) return 0;
    double ratio = bps_arm / bps_ref;
    return ratio >= 1.0 - HI_SFB_MIXRES_HOST_TOL
        && ratio <= 1.0 + HI_SFB_MIXRES_HOST_TOL;
}

static int csv_columns(const char *h)
{
    int n = 1;
    for (const char *p = h; *p; p++) if (*p == ',') n++;
    return n;
}

int hi_sfb_csv4_columns(void) { return csv_columns(HI_CSV4_HEADER); }
int hi_sfb_csv5_columns(void) { return csv_columns(HI_CSV5_HEADER); }
int hi_sfb_csv6_columns(void) { return csv_columns(HI_CSV6_HEADER); }
int hi_sfb_csv7_columns(void) { return csv_columns(HI_CSV7_HEADER); }
int hi_sfb_csv8_columns(void) { return csv_columns(HI_CSV8_HEADER); }
int hi_sfb_csv9_columns(void) { return csv_columns(HI_CSV9_HEADER); }
