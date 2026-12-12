/**
 * File: src/experiments/home_interference/hi_sfb.h
 * Author: Peichen Guo
 * Description:
 *   The ldir_sf_busy rows' VOCABULARY, CELL PLAN and GATE PREDICATES -- the
 *   parts of that experiment that are pure logic and can therefore be pinned
 *   by a unit test instead of by a four-hour campaign.
 *
 *   Design spec (the methodology authority):
 *   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md -- §2 is this file's glossary
 *   word for word, §4.0/§4.1 the matrix and the cell order, §5.3 the gates,
 *   §7 the frozen CSV schema.
 *
 *   THE QUESTION, in one paragraph, because every name below is shaped by it.
 *   A read that the snoop filter resolves -- the line is M in another core's
 *   L2 and comes back by a cache-to-cache forward -- is a BYSTANDER.  What
 *   happens to it when every request in the machine is aimed at its own CHA?
 *   Earlier experiments could not ask: the PA->CHA hash spread their pressure
 *   over 32 slices, so each snoop filter saw one request per 23 ns and was
 *   idle by any measure.  These rows aim the pressure (include/coherence/
 *   hi_lists.h) and then ask two things at once -- does the bystander's
 *   CRITICAL PATH lengthen (the probe's p50), and does the CHA's TOR fill up
 *   (the POSTED cost that sf_evict_ack proved the inserting core never waits
 *   for).  Both are primary; neither substitutes for the other.
 *
 *   WHY THE AXES ARE NAMED THIS WAY.  `press_sf` is what the pressure makes
 *   the snoop filter DO (hit and forward, or miss and insert); `victim_owner`
 *   is WHOSE entry the snoop filter BACK-INVALIDATES when it victimises (a
 *   core of this socket, or the CXL device across the link); `cha_rel` is
 *   WHERE the pressure lands relative to the probe (another CHA, the same CHA
 *   but disjoint sets, or the very same sets).  The three are independent, and
 *   the experiment is their product.
 *
 *   v1 -> v2 (2026-08-24, ds §0).  The third axis USED to be
 *   `press_owner in {home, xsock, dev}` and IT DID NOT EXIST.  CHA X's snoop
 *   filter tracks the home socket's own cores and -- when the home IS the
 *   device's socket -- the device; a core on the OTHER socket has no entry
 *   there at all, only a bit in the in-memory directory.  So `xsock` was never
 *   an owner, and the only cell in the whole v1 matrix that back-invalidated
 *   anything was `alloc.home x same`, whose target is always a local L2.  The
 *   question the axis was supposed to ask -- does a bystander queue longer
 *   when the evicted entry belongs to the DEVICE (a CXL link round trip)
 *   than when it belongs to a core (one mesh hop)? -- was not in the matrix.
 *   v2 renames the axis to what it measures and gives it its two real values;
 *   `xsock` survives as `press_site`, a PATH control that is not on the axis
 *   and not in the main figure.
 *
 *   PURE.  Nothing here allocates, spawns, or touches hardware.
 */

#ifndef HI_SFB_H
#define HI_SFB_H

#include <stdint.h>
#include <stddef.h>

#include "hi_plan.h"       /* HI_GATE_* -- HI_SFB_GATE_FORGIVEN names one     */

/* ---- §2's glossary, as enums -------------------------------------------- */

/* What the pressure's every request makes CHA X's snoop filter do.
 *
 * `nc` -- "miss and do NOT allocate" -- was a third value until 2026-08-22 and
 * was dropped (ds §11 item 10): it is `alloc` minus the insert, a pure-lookup
 * baseline, and at 300 Mop/s on one CHA that is still one lookup per 3 ns
 * against a pipeline that does one per cycle.  It was going to be flat by
 * construction.  The nc/c freedom lives on the PROBE instead (the interD_nc /
 * interD_c rows), where it names the hint of the measured read. */
typedef enum {
    HI_SFB_SF_FWD = 0,   /* lookup HITS an existing entry: snoop + forward   */
    HI_SFB_SF_ALLOC,     /* lookup MISSES: insert a new tracking entry       */
    HI_SFB_NSF
} hi_sfb_sf_t;

/* WHOSE SF ENTRY THE VICTIM TAKES -- and, because the pressure's cold-read
 * stream victimises the entries it inserted itself a lap earlier, equally
 * WHO IS PUSHING.  Two values, ordered by BACK-INVALIDATE DISTANCE, which is
 * also the figure's colour order (ds §7.5: host blue, dev purple).
 *
 * TWO, NOT THREE, AND THAT IS THE v2 CORRECTION (ds §2, §0).  A core on the
 * other socket cannot be an owner here: CHA X's snoop filter holds entries for
 * the home socket's own cores and -- when the home is the device's socket --
 * for the device, and nothing else.  The other socket's copies live in the
 * in-memory directory.  `xsock` is therefore not a value of this enum but of
 * hi_sfb_site_t below, and it is a PATH control rather than a point on the
 * axis.
 *
 * Under `fwd` there is no victim at all, and the word then means only "who is
 * the requester" -- which is still the thing the figure's colour separates. */
typedef enum {
    HI_SFB_OWN_HOST = 0, /* a core of the home socket: back-inval -> local L2 */
    HI_SFB_OWN_DEV,      /* the CXL device, port 0: back-inval -> CXL link    */
    /* BOTH GENERATORS AT ONCE, in one cell, at a fixed byte ratio (the
     * mixture line, ds 2026-08-26-sfb-mixture-line §2).  It is a THIRD value
     * of this axis and not a second axis, because what it changes is exactly
     * what the axis names: whose entry the snoop filter takes.  Under `host`
     * every victim is a core's, under `dev` every victim is the device's, and
     * under `mix` a set holds both owners' entries and each insert takes
     * whichever the replacement policy picks -- so an insert can CROSS, which
     * is the thing that line exists to price.
     *
     * It is only ever an `alloc` value: `fwd` has no victim at all, so a
     * mixture of two hitting streams is additive by construction and ds §4.0
     * does not run it. */
    HI_SFB_OWN_MIX,
    HI_SFB_NOWN
} hi_sfb_own_t;

/* WHERE A HOST REQUESTER SITS.  Not an axis (ds §2): `xsock` puts the
 * pressure on CHA X's RRQ, where the snoop filter allocates nothing for it,
 * so it cannot own a victim.  It is kept because it is a useful PATH control
 * -- does loading the UPI / RRQ / directory path make a bystander queue? --
 * and its data is v1's, reused, in an appendix figure only.
 *
 * Combines with HI_SFB_OWN_HOST only: the device has no socket to move to. */
typedef enum {
    HI_SFB_SITE_HOME = 0,  /* the home socket, i.e. CHA X's own IRQ          */
    HI_SFB_SITE_XSOCK,     /* the other socket, arriving over UPI on RRQ     */
    HI_SFB_NSITE
} hi_sfb_site_t;

/* The CXL.cache hint a DEVICE pressure issues with (ds §2 `press_hint`).
 * Empty -- HI_SFB_HINT_NONE -- for every host pressure, and the CSV column is
 * then EMPTY, not a default spelled out.
 *
 * `RdOwn` is the default for `alloc.dev(victim)` (ds §11 item 1): it takes the
 * line in E, which is the state a host cold read leaves too, so the two
 * `alloc(victim)` lines differ in the owner and not also in the state; it is
 * also the state sf_evict_ack measured its device-entry TOR cost in.
 * `RdShared` is the fallback if the DCOH turns out to behave differently for
 * E lines and G14 will not pass -- one register bit, no new code. */
typedef enum {
    HI_SFB_HINT_NONE = -1,
    HI_SFB_HINT_RDOWN = 0,
    HI_SFB_HINT_RDSHARED,
    HI_SFB_NHINT
} hi_sfb_hint_t;

/* Where the pressure lands relative to the probe's own line. */
typedef enum {
    HI_SFB_REL_DIFF = 0, /* all of it on CHA Y -- the CONTROL                */
    HI_SFB_REL_SAME,     /* all of it on CHA X, the OTHER half of the sets   */
    HI_SFB_REL_SAME_SET, /* all of it on CHA X, in the probe's OWN sets      */
    HI_SFB_NREL
} hi_sfb_rel_t;

/* How an `alloc` pressure's entry LEAVES the snoop filter.  Not an axis: it
 * is how `alloc` is implemented under each cha_rel, and it goes in the CSV
 * because the two are not the same SF action and a caption that compared them
 * without saying so would be comparing two experiments. */
typedef enum {
    HI_SFB_REL_BY_VICTIM = 0, /* capacity: the SF picks a victim, back-inval */
    HI_SFB_REL_BY_FLUSH,      /* the pool CLFLUSHes each line it just read   */
    HI_SFB_REL_BY_CLEANEVICT, /* the device's CleanEvict                     */
    /* `assoc` IS NOT A RELEASE, IT IS THE ABSENCE OF A CLAIM ABOUT ONE, and
     * it exists so that dcoh_set_assoc (doc/specs/2026-08-24-dcoh-set-assoc-
     * ds.zh.md) can drive the same device pressure without asserting which
     * mechanism let the line go.  That experiment MEASURES how many lines of
     * one host SF set the DCOH can hold at once, so the very quantity G14
     * turns into a verdict -- inserts per device op -- is its result, and a
     * gate that voided every cell whose ratio was not 1 or 2 would throw away
     * exactly the cells that answer the question.  Under `assoc` the ratio is
     * still COMPUTED and still written to the CSV; it is simply not judged
     * (ds §2, §5.3), and the arena's histogram is judged by G-B instead of by
     * G14's first half. */
    HI_SFB_REL_BY_ASSOC,
    /* `pinfit` IS THE TWIN CONTROL OF v2.1's PIN CONSTRUCTION (ds §14.3), and
     * like `assoc` it is a statement about the CELL rather than about a
     * mechanism the entry left by.  v2.1 builds `alloc.dev(victim)` by having
     * the HOST pin P ways of each set of the band while the device holds
     * N_dev = 4 lines of the same sets: P + N_dev >= 26 leaves the snoop
     * filter no free way, so it must victimise, and the oldest entry is the
     * device's (a DCOH hit never reaches the host to refresh it).  `pinfit` is
     * the SAME cell with ONE pin line per set removed -- P + N_dev <= 25, so
     * everything fits, the device re-reads all hit, and nothing is released at
     * all.  The two lines differ in one line per set and in nothing else, so
     * their difference is the price of a device victim; and `pinfit`'s own
     * near-zero insert rate (G16) is what proves the pin pool really holds the
     * ways it claims.  BY NAME ONLY: nothing may default into it. */
    HI_SFB_REL_BY_PINFIT,
    HI_SFB_NRELEASE
} hi_sfb_release_t;

/* Canonical names, shared by the CLI, the CSV, the manifest and the figure's
 * legend.  ONE vocabulary (CLAUDE.md's rule for a design spec): a figure whose
 * legend says something the CSV does not is a figure nobody can re-derive. */
extern const char *const HI_SFB_SF_NAMES[HI_SFB_NSF];        /* fwd, alloc     */
extern const char *const HI_SFB_OWN_NAMES[HI_SFB_NOWN];      /* host, dev, mix */
extern const char *const HI_SFB_SITE_NAMES[HI_SFB_NSITE];    /* home, xsock    */
extern const char *const HI_SFB_HINT_NAMES[HI_SFB_NHINT];    /* RdOwn, RdShared*/
extern const char *const HI_SFB_REL_NAMES[HI_SFB_NREL];
extern const char *const HI_SFB_RELEASE_NAMES[HI_SFB_NRELEASE];

/* Parse one canonical name.  Returns the enum value, or -1. */
int hi_sfb_sf_parse(const char *s);
int hi_sfb_own_parse(const char *s);
int hi_sfb_site_parse(const char *s);
int hi_sfb_hint_parse(const char *s);
int hi_sfb_rel_parse(const char *s);
int hi_sfb_release_parse(const char *s);

/**
 * hi_sfb_owner_v1_parse - the RETIRED --press-owner spelling, as a v2 pair.
 *
 * v1's one word carried two independent facts, which is why the axis was
 * wrong.  This is the only place that knows the translation, and both the CLI
 * alias and extract_sfb.py's schema-4 mapping (ds §7) must agree with it:
 *
 *      home   ->  (host, home)
 *      xsock  ->  (host, xsock)
 *      dev    ->  (dev,  home)
 *
 * Returns 0 and fills @own / @site, or -1 for anything else.  It is scheduled
 * for deletion once the v2 normal campaign has run and the RUNBOOK is updated
 * (ds §11 item 8) -- it exists so that a v1 command line reproduces a v1 run
 * byte for byte in the meantime.
 */
int hi_sfb_owner_v1_parse(const char *s, hi_sfb_own_t *own, hi_sfb_site_t *site);

/* ---- the matrix (§4.0) --------------------------------------------------- */

/**
 * hi_sfb_combo_ok - is (press_sf, victim_owner, press_site, cha_rel) a cell?
 *
 * @home_is_ls: 1 when the probe's line is homed on the socket the device and
 *              its HDM attach to (node 1 here).  It is the ONLY topology fact
 *              this predicate needs, and it decides two whole columns.
 *
 * THE PRUNING RULES, and each is a mechanism and not a preference:
 *
 *  - `dev` AS OWNER NEEDS A HOME-SOCKET SNOOP FILTER.  The device's copies of
 *    host memory are tracked in the home socket's SF only when the home IS the
 *    device's socket; for a line homed on the other socket the device is just
 *    another remote agent in the in-memory directory
 *    (project memory: device coherence tracking, two-structure model).  On an
 *    RS-home row a device pressure would be RRQ traffic wearing a device
 *    label -- the same cell as the `xsock` control, twice.  ds §3.4 rule 2 is
 *    what prunes the three RS rows' device columns.
 *  - `dev` HAS NO SECOND SOCKET.  press_site names where a HOST requester
 *    sits; the device sits on one link and cannot be moved, so
 *    (dev, xsock) is not a cell, it is a typo.
 *  - `xsock x alloc x same_set` DOES NOT EXIST.  A remote requester's copy is
 *    recorded in the in-memory directory, not in this CHA's snoop filter, so
 *    "in the probe's own SF sets" names nothing.
 *
 * `fwd.dev` IS NOW A CELL (v2).  v1 pruned it as "tier 2, its ceiling is the
 * device's snoop response rate": that is still true, and it is now written
 * down as a BLIND SPOT (ds §10 item 7) instead of a pruning rule, because the
 * question it answers -- is a device requester's hitting stream more expensive
 * for a bystander than a host requester's? -- is half of what v2 exists to
 * ask.  Its ladder simply does not reach `fwd.host`'s top rung, and the gate
 * that says so is G15 (the pressure holder falling behind).
 *
 * Returns 1 when the cell exists, 0 when it is pruned.  @why (may be NULL)
 * receives a one-line reason for a pruned cell -- the runner prints it, so a
 * user who asked for a cell that cannot exist is told which rule removed it
 * rather than getting an empty sweep.
 */
int hi_sfb_combo_ok(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_site_t site,
                    hi_sfb_rel_t rel, int home_is_ls, const char **why);

/**
 * hi_sfb_release_for - which release a cell must use (§12 constraint 3).
 *
 * `alloc` inside the probe's OWN sets may only be run with a BOUNDED
 * footprint: an ordinary capacity `alloc` fills those sets to 25 ways within
 * microseconds and then evicts the holder's M lines, and at that point the
 * cell has become an eviction experiment (which is sf_cliff_two_sided's, not
 * this one's).  So same_set forces flush (host) / CleanEvict (device), and
 * every other cha_rel keeps the capacity victim -- which is safe there because
 * the set halves are disjoint.
 *
 * @requested: the user's --press-release, or -1 for "whatever this cell is".
 *
 * THE DEVICE DEFAULT FLIPPED IN v2, and it is the whole point of the release
 * column.  v1 ran the device pressure with a 2^13-line arena, 8 lines per set:
 * far below 25 ways, so the snoop filter never victimised and the entries left
 * only when the DCOH ran out of its 4096 lines and sent CleanEvict.  That is a
 * fine control -- it prices the device insert path with no victim in it -- but
 * it is not the cell v2 needs.  `victim` is now the default: a 2^11-line arena
 * packed 64 to a set inside a K = 32 band, which is over 25 ways, so every
 * insert victimises, and (because the band holds nothing but device lines) the
 * entry that goes is the device's own.  `cleanevict` stays reachable by asking
 * for it explicitly, and that is the ds §3.4 control row.
 *
 * `assoc` IS ACCEPTED FROM @requested ONLY, never defaulted to: it says the
 * caller is running dcoh_set_assoc and does not claim a release at all, and
 * defaulting to it would silently turn ldir_sf_busy's device cell into an
 * ungated one.  It is a device `alloc` outside the probe's own sets, exactly
 * like the two real releases.
 *
 * Returns the release, or -1 for a `fwd` cell (which allocates nothing and has
 * no release at all: the CSV column stays EMPTY, never 0).  A @requested that
 * this cell cannot honour is IGNORED here and refused by the CLI, which is the
 * layer that can print the user's own word back at them.
 */
int hi_sfb_release_for(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_rel_t rel,
                       int requested);

/* ---- which ingress queue witnesses the pressure (§5.1, amended 2026-08-24) --- */

/* A CHA's three request ingress queues.  Which one a request lands in is a
 * property of WHERE THE REQUESTER SITS relative to that CHA, not of what the
 * request is: a core of the CHA's own socket arrives on IRQ, anything that
 * came over UPI on RRQ, the CXL device on PRQ.
 *
 * The values match home_interf_probe.c's sfb_q_t and bw_pmon.c's three
 * per-queue group flavours; the unit test pins the correspondence. */
typedef enum { HI_SFB_Q_IRQ = 0, HI_SFB_Q_PRQ, HI_SFB_Q_RRQ, HI_SFB_NQ }
        hi_sfb_q_t;

#define HI_SFB_QBIT(q) (1u << (unsigned)(q))

/**
 * hi_sfb_press_qmask - the queues of CHA X that the PRESSURE arrives on.
 *
 * @sf:   `fwd` makes TWO requests per line (the consumer's read and the
 *        pair-holder's re-write) and EITHER can witness it; `alloc` makes one.
 * @own:  `dev` puts the requester on the CXL port, i.e. PRQ, wherever the
 *        host threads are.
 * @site: for a HOST requester, which socket it sits on -- `home` is CHA X's
 *        own IRQ, `xsock` arrives over UPI on RRQ.  Ignored for `dev`.
 *
 * Returns a bitmask of HI_SFB_QBIT(), or 0 for a triple that is not a cell.
 *
 * CHA X IS ON THE HOME SOCKET BY DEFINITION, so "home" means IRQ and "xsock"
 * means RRQ, whichever socket the PROBE happens to run on.  That is the whole
 * asymmetry this predicate exists to express: a `fwd` whose holder was moved
 * across UPI straddles two queues and can be witnessed from either side, while
 * an `alloc` has exactly one requester and lands on exactly one queue.
 *
 * `fwd.dev` DOES NOT STRADDLE.  Its second party is a PRESSURE HOLDER (ds
 * §3.3) -- the ring holder's contract one pool over, there to put the arena in
 * M so the device's read hits -- and a holder is not a requester any more than
 * the ring's holder is the probe.  The pressure is port 0, on PRQ alone.
 */
unsigned hi_sfb_press_qmask(hi_sfb_sf_t sf, hi_sfb_own_t own,
                            hi_sfb_site_t site);

/**
 * hi_sfb_witness_q - the queue PASS 5 must count, or -1 when pass 1 suffices.
 *
 * @sf, @own, @site: the pressure.
 * @probe_q:  the queue the PROBE's requests arrive on at CHA X, i.e. the queue
 *            pass 1 spends all four of the CHA's counters on (§5.1).
 *
 * Returns an hi_sfb_q_t when the pressure cannot be seen on @probe_q and a
 * FIFTH pass must count its queue instead, or -1 when @probe_q already
 * carries the pressure and pass 1 is a sufficient witness.
 *
 * WHY THIS EXISTS.  G8 and G10 both ask "did the pressure land on CHA X", and
 * both read pass 1's insert slot to answer -- a counter that is filtered to
 * @probe_q.  On three of the eight host lines the pressure arrives on the
 * OTHER queue, so that counter cannot see it at any rung and the two gates
 * fail while every other counter in the run says the pressure is working.
 *
 * MEASURED, `sfb_interC` x `fwd.host` (v1 spelling `fwd.home`), 2026-08-23
 * (log/ldir_sf_busy/host_20260823_2142/, 122 cells): the probe crosses UPI so
 * pass 1 counted RRQ, the pressure's consumers and pair-holders were both on
 * the home socket and arrived on IRQ, and CHA X's counted insert rate moved
 * 7.73 M/s -> 7.50 M/s -- 2.9 % -- while the pressure delivered 11.46 GiB/s,
 * about 192 M lines/s.  Every one of the 40 gate failures was a pass-1 cell;
 * no pass-2/3/4 cell failed anything.
 *
 * Counting both queues in ONE pass is not possible: that is eight counters and
 * the CHA has four.  So the answer is a fifth group, run only on the lines
 * that need it -- which is what this predicate decides.
 *
 * v2 ADDS A WHOLE CLASS OF SUCH LINES (ds §5.2 pass 5): on the `sfb_intraC`
 * row the probe is a host core (IRQ) and every `*.dev` pressure arrives on
 * PRQ, so all four of the new device pressures on that row take pass 5.  That
 * is also where G14's insert-per-op ratio has to be read from.
 *
 * The full queue table, the evidence and the three lines it unblocks are in
 * doc/opened_issues/ldir_sf_busy/gate_witness_queue.md.
 */
int hi_sfb_witness_q(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_site_t site,
                     hi_sfb_q_t probe_q);

/* ---- the cell plan (§4.1) ------------------------------------------------ */

/* THE MIXTURE-RESIDENT LINE'S ARM (ds 2026-08-26-sfb-mixture-resident §3.3).
 *
 * Three cells at the same rung that differ in ONE thing: what the device is
 * doing to the snoop-filter sets the host cold-read pool is inserting into.
 *
 *   HOST_ONLY  port 0 parked.  The band's own baseline, and NOT the figure's
 *              `alloc.host` line: the same GiB/s aimed at K = 512 sets
 *              instead of the half's 1024 inserts twice as fast per set, so
 *              the two curves are not interchangeable (ds §10 item 6).
 *   RESIDENT   the N_dev = 4 per set family, 1:1 onto DCOH buckets.  It fits
 *              (W = 4), so the device HOLDS its lines and only lets one go
 *              when the host's insert takes it -- the back-invalidation this
 *              line prices.
 *   NONRES     the SAME band, the SAME sets, the SAME host arena, and a
 *              family four times the ways per bucket.  The device thrashes
 *              and hands each entry back itself (CleanEvict), so the snoop
 *              filter never has to choose.  The negative control: it isolates
 *              "who released the entry" from "the device was making traffic".
 *
 * THE ARM IS NOT --arena-band-bits, and that is a correction to ds §3.3 the
 * code forced.  The spec proposed building NONRES by collapsing the band
 * (2045 -> 0).  That also moves the HOST pool, which is enumerated from the
 * same filter the family is solved against -- so the arm would have changed
 * both halves at once and the difference would carry two variables.  Same
 * band, bigger family, is the one-variable version. */
typedef enum {
    HI_SFB_ARM_HOST_ONLY = 0,
    HI_SFB_ARM_RESIDENT,
    HI_SFB_ARM_NONRES,
    HI_SFB_NARMS
} hi_sfb_mix_arm_t;

/* Indexed by hi_sfb_mix_arm_t; the CSV's mix_arm column is these strings. */
extern const char *const HI_SFB_MIX_ARM_NAMES[];

/* Parse one arm name, or -1. */
int hi_sfb_mix_arm_parse(const char *s);

/* One planned cell of an sfb sweep.  The (row, press_sf, press_owner) triple
 * is fixed for a whole invocation -- one process is one LINE of the figure --
 * so a cell varies only in the four fields below. */
typedef struct {
    int          rep;
    int          cell_seq;
    double       rung_gib_s;   /* the pressure's target; 0 = parked, <0 = unpaced */
    int          pmon_pass;    /* 1..35; 5 = the pressure-queue witness, and
                                * 6..35 are the v2.3 queue census (ds
                                * 2026-08-25 update §5).  hi_sfb_plan() does
                                * not interpret the number -- the probe maps it
                                * to a group -- so widening the range needed no
                                * change here.                               */
    hi_sfb_rel_t rel;
    /* The mixture-resident line's arm.  HI_SFB_ARM_HOST_ONLY on every other
     * line, where it is never read -- the probe only consults it when
     * cfg->mix_press is set, so an ordinary run's cells are unchanged. */
    hi_sfb_mix_arm_t arm;
} hi_sfb_cell_t;

typedef struct {
    const double       *rungs;
    int                 nrungs;
    const hi_sfb_rel_t *rels;      /* the cha_rel values to interleave       */
    int                 nrels;
    const int          *passes;    /* the PMON passes to run, in order       */
    int                 npasses;
    int                 reps;
    /* Non-zero: run passes 3 and 4 only at the FIRST, MIDDLE and LAST rung
     * (ds §11 item 4).  Passes 1 and 2 carry the result; 3 and 4 are
     * attribution and self-witness, and running them at every rung doubles a
     * four-hour campaign for numbers that only have to be read at the ends and
     * the knee. */
    int                 pass34_ends_only;
    /* The mixture-resident line's arms, interleaved INSIDE the rung (ds §4.2).
     * NULL / 0 (every other line) expands exactly as before and stamps
     * HI_SFB_ARM_HOST_ONLY on every cell. */
    const hi_sfb_mix_arm_t *arms;
    int                     narms;
} hi_sfb_plan_cfg_t;

/**
 * hi_sfb_plan - expand a sweep into cells.
 *
 * THE ORDER IS rep -> rung -> arm -> pass -> cha_rel, AND cha_rel INNERMOST IS THE
 * WHOLE POINT (ds §4.1's exception).  Pass 1 reads TOR_OCCUPANCY, whose unit
 * is uncore cycles, and `same` minus `diff` is one of this experiment's two
 * primary signals.  Collecting all the `same` cells and then all the `diff`
 * cells puts minutes of uncore drift inside that subtraction -- they have
 * measured +1196 vs +700 cycles for the same quantity on an unpinned uncore.
 * Pinning the uncore is necessary and not sufficient; interleaving the two
 * relations trial by trial is the second line of defence.
 *
 * The spec allows passes 2-4 to be collected in blocks (they are counts, not
 * cycles); interleaving them too costs nothing and keeps ONE expansion order,
 * so there is no second order for a reader to get wrong.
 *
 * THE ARM SITS INSIDE THE RUNG for the same reason cha_rel sits inside the
 * pass (mixture-resident ds §4.2).  The mixture-resident line's whole reading
 * is one arm MINUS another at the same rung, to a resolution of +-5 ns.  Three
 * arms collected as three blocks would put minutes of machine drift inside
 * that subtraction -- the failure sf_evict_ack's matrix4 caught, where a
 * block-ordered smoke produced a perfect-looking 19 ns mechanism that was two
 * blocks at different points of the same drift.
 *
 * Returns the number of cells written, or -1 if the expansion needs more than
 * @max -- never a truncated plan, which would look complete to a caller that
 * does not separately know the cell count.
 */
int hi_sfb_plan(const hi_sfb_plan_cfg_t *cfg, hi_sfb_cell_t *out, int max);

/* Does @rung_idx get passes 3 and 4 under `ends only`? (first, middle, last) */
int hi_sfb_pass34_here(int rung_idx, int nrungs);

/* ---- the gates (§5.3) ---------------------------------------------------- */

/* ds §5.3 G7: a list whose sampled purity falls below this is thrown away --
 * the enumeration disagreed with the machine, and the run must stop rather
 * than aim 99 % of its traffic at CHA X and the rest somewhere else. */
#define HI_SFB_PURITY_MIN   0.99
/* ds §5.3 G8: on a `diff` cell, CHA X's insert rate must stay within this
 * factor of the rung-0 rate -- i.e. the control really did land elsewhere. */
#define HI_SFB_DIFF_INS_MAX 1.20
/* On a `same` cell, how much of the pressure may show up on the CONTROL slice
 * before the aiming is not aiming. */
#define HI_SFB_ELSEWHERE_MAX 0.20
/* ds §5.3 G10: on a `same` cell, CHA X's insert rate must be AT LEAST the
 * rung-0 rate plus this fraction of the pressure's own request rate.
 *
 * A LOWER BOUND, NOT A BAND, and that is a correction to the spec that the
 * machine forced.  §5.3 asks for [0.9, 1.1] x (base + pool), which assumes ONE
 * CHA request per line the pressure moves.  The `fwd` generator makes TWO: a
 * pair round trip is the consumer's read (the forward) plus the holder's
 * re-write (the invalidation), and both are requests at CHA X.  Measured
 * 2026-08-22 at the unpaced rung: base 30.0M/s, pressure 194.4M lines/s,
 * CHA X 401.6M inserts/s -- 1.91 inserts per line, which the band would call
 * a failure on the very cell where the concentration worked perfectly.
 *
 * The requests-per-line ratio is a property of the GENERATOR (one for a plain
 * read, two for a read/re-write round trip, and an `alloc` with a flush adds
 * its CLFLUSH), so a gate must not pin it.  What the gate is FOR is "the
 * pressure landed on CHA X and not somewhere else", and the lower bound says
 * exactly that.  Its mirror, G8, is what catches the other direction: on a
 * `diff` cell CHA X must NOT rise. */
#define HI_SFB_CONC_LO      0.80
/* ds §5.3 G9, the `fwd` half: SF HITS per insert at CHA X.  A `fwd` pressure
 * whose lookups are not hitting the snoop filter is not doing what its name
 * says.
 *
 * The spec says "snoops per insert" and names SNOOPS_SENT; that event does
 * not see an intra-socket SF-hit forward on this part (the evidence is in
 * bw_pmon.c's BW_PMON_SFB_SF_STATE comment), so the witness is the SF LOOKUP
 * HIT itself -- the same statement about the same request, read from the
 * structure under test instead of from the home agent. */
#define HI_SFB_SF_HIT_PER_INS_MIN 0.40
/* WHY 0.40 AND NOT THE SPEC'S 0.80.  Measured on this rig 2026-08-22, the
 * `fwd` pressure holds LLC_LOOKUP.SF_ANY / TOR_INSERTS.IA at 0.50 at every
 * rung -- 15.0M hits over 30.0M inserts unloaded, 201.0M over 402.2M at the
 * ceiling -- because a pair round trip is two CHA requests and one of them is
 * the SF hit.  0.80 could not be reached by construction.  0.40 sits below
 * the measured floor with room for drift, and still catches the failure the
 * gate exists for: a pressure whose lookups stopped hitting the snoop filter
 * is not `fwd` pressure any more. */

/* The gate bits these rows add to gate_flags.  gate_flags is ONE integer
 * column, so more bits do not touch either frozen CSV header (hi_plan.h). */
#define HI_SFB_GATE_PURITY     0x20000  /* G7  */
#define HI_SFB_GATE_MAP        0x40000  /* G11 */
#define HI_SFB_GATE_DIFF       0x80000  /* G8  */
#define HI_SFB_GATE_PRESS_SELF 0x100000 /* G9  */
#define HI_SFB_GATE_CONC       0x200000 /* G10 */
#define HI_SFB_GATE_WALK       0x400000 /* G12 (device rows)               */
#define HI_SFB_GATE_SAMPLES    0x800000 /* G13 */
/* G15 (v2): `fwd.dev`'s PRESSURE HOLDER fell behind port 0's cursor, so some
 * of the device's reads found the arena line clean and did not make CHA X's
 * snoop filter forward anything.  Exactly G2's failure, one pool over. */
#define HI_SFB_GATE_PRESS_HOLDER 0x1000000
/* mixture_pressure (ds 2026-08-26 §5.3).  G22 is judged per CELL, in the
 * window, on the pin construction only; G23 refuses at calibration time and
 * so normally never reaches a cell -- it carries a bit anyway because the
 * `nonres` negative control runs DELIBERATELY collapsed (--arena-band-bits 0)
 * and its rows must be legible as "the band was not 1:1" from the CSV alone. */
#define HI_SFB_GATE_RESIDENT     0x2000000  /* G22 */
#define HI_SFB_GATE_BUCKET       0x4000000  /* G23 */
/* G18b (2026-08-26): the per-cell CLST RE-ARM did not go through, so this
 * cell's monitor counters are "no capture", not "no snoops".  It is its own
 * bit and not folded into any existing one because it is the ONLY thing that
 * separates the two, and the difference is this investigation's whole
 * subject. */
#define HI_SFB_GATE_CLST         0x8000000  /* G18b */
/* THE MIXTURE LINE'S DELIVERY GATE (mixture-line ds §5.2, G-M1 and G-M2), and
 * the two share ONE bit because they void a cell for one reason: this cell's
 * x coordinate is not the x the ladder asked for.  G-M1 says a half missed
 * its commanded rate, G-M2 says the two halves did not come out in the
 * designed proportion -- and either way the point sits at a bandwidth and a
 * mixture nobody designed, so the additive prediction would be evaluated in
 * the wrong place.
 *
 * G-M3 (the two arenas share their sets) gets NO bit: it is arithmetic over
 * two histograms, known before a line is touched, so it REFUSES the whole
 * line at calibration instead of marking cells. */
#define HI_SFB_GATE_MIX_RATE     0x10000000 /* G-M1 + G-M2 */
/* G-R3 (mixture-resident ds §5.2): the HOST half delivered the same rate on
 * this arm as it did on the same (rep, rung)'s `host_only` arm.
 *
 * WHY THE MIXTURE-RESIDENT LINE NEEDS A DIFFERENT RATE GATE FROM G-M1.  There
 * the device half had a commanded Mop/s and the gate compared each half
 * against its own command.  Here the device runs CLOSED-LOOP -- its rate is a
 * reading, not a parameter -- so there is nothing to compare it to, and the
 * only rate that must hold still is the host pool's: the whole line is three
 * arms differenced at a fixed host share, so a host half that slowed down
 * because the device was in the way moves the x of the point being
 * subtracted.  The comparison is against the SAME (rep, rung)'s `host_only`
 * arm, which the plan's arm order collects first. */
#define HI_SFB_GATE_MIX_HOST     0x20000000 /* G-R3 */
/* What --strict FORGIVES, and it is ONE bit: HI_GATE_SATURATED (hi_plan.h) is
 * the ladder hitting a ceiling, which is where the ladder was aimed, so the
 * cell measured what it was asked to.  Every other bit stops the campaign.
 *
 * Resist widening this.  A gate that fires and does not stop anything is a
 * gate nobody reads -- see the G8 note below for the run where that would
 * have cost a whole campaign. */
#define HI_SFB_GATE_FORGIVEN   (HI_GATE_SATURATED)

/* WHAT VOIDS A CELL WITHOUT STOPPING THE RUN -- and it is ONE bit, for one
 * measured reason (ds 2026-08-21-ldir-sf-busy §5.3 G2, amended 2026-08-23).
 *
 * G2 asks `holder_late_blocks == 0`, and that criterion is UNCHANGED: a cell
 * that trips it did not measure a forward for some of its reads and must not
 * reach a figure.  What changed is the RESPONSE.  G2 is tested at every ring
 * block boundary, and the probe crosses ~43000 of them per cell and ~6
 * MILLION per line, so an absolute zero over a whole campaign is a claim
 * about 50 million independent events.  Measured on this box:
 *
 *   healthy cell   0, or 1 late block in 43262 boundaries  (2.3e-5)
 *   starved cell   12435-13260 late in ~12900              (9.6e-1)
 *
 * Four and a half orders apart, and the starved population is also visible in
 * G1 (fwd/hop 0.94 against 1.008).  The tight case is a `cha_rel = diff`
 * cell: the probe runs at full speed there, so the holder's budget is only
 * Wa = 2 block times = ~137 us, the smallest in the matrix, and every
 * sporadic late this experiment has ever recorded is on a `diff` cell.
 *
 * So the bit is set, the cell is dropped -- extract_sfb.py has listed 0x400
 * in GATE_REFUSE since 2026-08-22 and names the cell in provenance.json --
 * and the SWEEP continues.  The systematic case is still fatal, by RATE:
 * HI_SFB_G2_MAX_FRAC of the run's cells.  The 2026-08-22 `alloc.home` line
 * (48 of 144 = 33 %) still stops; the 2026-08-23 `fwd.home` line (1 of 144 =
 * 0.7 %) runs on.
 *
 * DO NOT ADD A SECOND BIT HERE without the same evidence.  G8 and G10 also
 * drop a cell in extract_sfb.py, and they belong in neither list: a `diff`
 * control that moved or a pressure that did not concentrate is SYSTEMATIC --
 * every cell at that rung is void and the line is worthless, which is exactly
 * what stopping the run is for.
 *
 * THE SECOND BIT, ADDED 2026-08-24 WITH THE SAME EVIDENCE (ds §5.3 G15).
 * HI_SFB_GATE_PRESS_HOLDER is G2's criterion applied to `fwd.dev`'s pressure
 * holder: the same per-block lateness test, the same sporadic-vs-systematic
 * split, the same 5 % rate.  It qualifies for this list for the reason G8 and
 * G10 do not -- it is judged per BLOCK, over millions of boundaries, so an
 * absolute zero is not a statement anyone can make -- and it is a fresh pool
 * whose ceiling is unknown, which is precisely why the run must report the
 * void RATE (ds §10 item 7) rather than stop at the first late block. */
#define HI_SFB_GATE_CELL_VOID  (HI_GATE_HOLDER_LATE | HI_SFB_GATE_PRESS_HOLDER)
#define HI_SFB_G2_MAX_FRAC     0.05

/**
 * hi_sfb_gate_conc - G10, the CONCENTRATION gate.
 *
 * @x_ins_per_s: CHA X's measured TOR insert rate this cell.
 * @y_ins_per_s: the CONTROL slice's, in the SAME window.
 * @pool_per_s:  the pressure's own line rate, from its achieved bandwidth.
 *
 * Returns 1 when most of the pressure showed up at X and almost none at Y.
 *
 * BOTH TERMS ARE MEASURED IN THIS CELL, and that is a correction the machine
 * forced.  The spec compares against the rung-0 baseline -- CHA X's rate with
 * the pressure parked -- but that baseline is not a constant: it is the probe
 * and the holder, and THEY SLOW DOWN under load, which is the effect the whole
 * experiment is measuring.  Measured 2026-08-22 on `alloc.home x same`: the
 * probe went 66.7 -> 223.0 ns, so the probe+holder share of CHA X fell from
 * 29.9M/s to about 9M/s, and a gate of "base + 0.8 x pool" demanded 64.7M/s
 * from a cell that carried 52.8M/s and had the ENTIRE pressure on it (CHA Y
 * idle at 0.06M/s).  It failed 24 cells where the aiming was perfect.
 *
 * X and Y in one window cancel that: whatever the probe is doing, it is doing
 * it to both figures at once.
 *
 * WHY IT IS A GATE AND NOT A PLOT.  Everything downstream reads as "N requests
 * per second on ONE snoop filter".  If the pressure's addresses were not
 * actually concentrated -- a stale map, a purity hole, a band that silently
 * fell back to the whole slice -- the x axis is a claim about a load that
 * never existed, and the flat probe curve that results is the most convincing
 * possible version of the wrong answer.
 */
int hi_sfb_gate_conc(double x_ins_per_s, double y_ins_per_s, double pool_per_s);

/* G8, the CONTROL's own gate.  BOTH terms, both fatal: on a `diff` cell the
 * pressure must have landed on CHA Y (@y_ins_per_s carries it) and must NOT
 * have moved CHA X (@x_ins_per_s stays near @base_per_s, its rung-0 rate).
 *
 * The upper bound may keep using the rung-0 baseline where G10 could not: a
 * baseline that over-estimates only makes an upper bound more forgiving, never
 * falsely strict.  The Y term is the one without which a `diff` cell whose
 * pressure went nowhere at all would pass as a control.
 *
 * WHAT THE X TERM ACTUALLY CATCHES (2026-08-23, and it earned its keep).  An
 * alloc.home ladder failed it from rung 1.5 up: CHA X went 30.2 -> 35.1 ->
 * 44.9 -> 49.9 M ins/s while the pressure was provably on CHA Y.  The tempting
 * reading was physics -- an `alloc` generator is also a 2.5 GiB/s cold-read
 * stream, so "of course" the machine feels it everywhere -- and the tempting
 * fix was to make the term non-fatal.  BOTH WERE WRONG.  Re-running the same
 * command reproduced the probe exactly (p50 117.9 -> 115.7 ns, achieved
 * bandwidth identical to two digits) and CHA X's rate INVERTED, 27.4 -> 22.2
 * -> 16.7 M ins/s, which is just probe + holder slowing down, the model's own
 * prediction.  The separator was slot 3 of this same pass: CHA X's IRQ rejects
 * were 1.37 BILLION in the bad run against 47 THOUSAND in the good one, and
 * already 74x the floor at RUNG 0, with the pool parked -- i.e. before the
 * experiment had done anything.  Another tenant was on the box, and the run
 * had bypassed run_sfb_host.sh's rig lock and its 60 s clear window.
 *
 * So: when this gate fires, the FIRST hypothesis is not the mechanism under
 * test.  It is "someone else is on this machine" -- read rxc_rej_x on the same
 * cell, look at rung 0, and check `ps -eo comm=` before believing anything.
 * Contamination is what this term is for; it is why it stays fatal. */
int hi_sfb_gate_diff(double x_ins_per_s, double y_ins_per_s,
                     double base_per_s, double pool_per_s);

/* The X half of G8 on its own, so the raw log can NAME which term failed.
 * Not a separate verdict: hi_sfb_gate_diff is the gate. */
int hi_sfb_gate_diff_xquiet(double x_ins_per_s, double base_per_s);

/**
 * hi_sfb_gate_conc_quiet - G10's UPPER half alone: elsewhere stayed quiet.
 *
 * @other_ins_per_s: the control slice's insert rate (CHA Y on a `same` cell).
 * @pool_per_s:      the pressure's own op rate.
 *
 * G10 is two statements: the pressure landed on CHA X (a LOWER bound on X)
 * and it landed nowhere else (an UPPER bound on Y).  The first one cannot be
 * asked of a dcoh_set_assoc cell, because "CHA X saw few inserts" is that
 * experiment's RESULT -- a family the DCOH holds makes no host requests at
 * all, and a gate that voided those cells would delete exactly the rungs that
 * bracket N*.  The second one is untouched by that and still catches a
 * mis-aimed arena, so `assoc` judges it and records the other.
 *
 * (The aiming itself is gated elsewhere and harder: plat_walk_verify() on the
 * whole family, G-B on its per-set histogram, and G7's CHA hammer.)
 *
 * Returns 1 when the control slice is quiet enough.
 */
int hi_sfb_gate_conc_quiet(double other_ins_per_s, double pool_per_s);

/**
 * hi_sfb_gate_self - G9, the pressure's SELF-WITNESS.
 *
 * @sf:            which pressure this is.
 * @own:           whose entry the victim takes / who the requester is.
 * @site:          where a host requester sits.
 * @sf_evict_per_s: SF_EVICTION rate at CHA X (pass 4).
 * @sf_hit_per_ins: LLC_LOOKUP.SF_ANY per TOR insert at CHA X (pass 4) -- the
 *                 pressure's lookups that FOUND an entry.
 * @dir_update_per_ins: DIR_UPDATE per insert at CHA X (pass 4).
 *
 * Returns 1 when the pressure is doing what its name says.  A flat probe
 * curve is a RESULT only if this passed; without it, "the snoop filter is not
 * a bottleneck" and "the pressure generator did nothing" are the same picture.
 *
 * IT REFUSES `alloc.dev` ON PURPOSE, returning 0.  A device `alloc` cannot be
 * witnessed by any of the three numbers above -- which of the two device
 * releases actually happened is a statement about PRQ inserts per DEVICE OP,
 * a ratio this function is not given -- so v2 splits it out into
 * hi_sfb_gate_dev_self() below.  v1 returned an unconditional 1 here, which is
 * how a device line could have produced a whole figure without ever proving
 * the snoop filter did anything; a caller that has not wired G14 must fail the
 * gate, not pass it.
 */
int hi_sfb_gate_self(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_site_t site,
                     double sf_evict_per_s, double sf_hit_per_ins,
                     double dir_update_per_ins);

/* A flush line's evictions may reach this multiple of the same run's rung-0
 * ambient before G-F1a calls the construction failed (ablation ds §4). */
#define HI_SFB_FLUSH_EVICT_AMBIENT_X 2.0

/**
 * hi_sfb_gate_self_rel - G9, aware of how the pressure RELEASES its entries.
 *
 * @release:               HI_SFB_REL_BY_* as resolved by hi_sfb_release_for().
 * @sf_evict_ambient_per_s: the SAME run's rung-0 SF_EVICTION rate at CHA X.
 *
 * Same contract as hi_sfb_gate_self() for every release but `flush`, which it
 * INVERTS.  A `flush` pool (ablation ds §2.1, v2.6 F1) is the victim control:
 * it reads the same lines at the same rate and CLFLUSHes each one, so the set
 * never fills and no capacity victim is taken.  Its witness is that
 * SF_EVICTION stays at ambient -- and G9's usual test, `sf_evict_per_s > 0`,
 * would PASS precisely the runs where the flush failed to release.  A gate
 * that passes its own failure mode is worse than no gate, which is why this
 * exists rather than the caller skipping G9 on flush lines.
 *
 * With no ambient to compare against it returns 0: a verdict needs a baseline.
 */
int hi_sfb_gate_self_rel(hi_sfb_sf_t sf, hi_sfb_own_t own, hi_sfb_site_t site,
                         int release, double sf_evict_per_s,
                         double sf_hit_per_ins, double dir_update_per_ins,
                         double sf_evict_ambient_per_s);

/* ---- G14: the DEVICE pressure proves its own release (v2, ds §5.3) ------- */

/* THE HALF THE CALIBRATION CAN CHECK.  A walker family is an affine subspace,
 * and its first 2^k members are NOT spread evenly over the K sets of a band
 * (ds §8.5 step 4) -- which sets they hit depends on which PA[14:6] bits the
 * kept masks carry.  `alloc.dev(victim)` only works if EVERY set the arena
 * touches is over-subscribed, because a set that holds fewer than 25 lines is
 * a set the snoop filter never victimises, and those laps are then silently
 * `cleanevict` cells wearing a `victim` label.  32 is 25 ways plus headroom. */
#define HI_SFB_G14_SET_MIN          32

/* THE HALF THE RUN CHECKS, as PRQ inserts at CHA X per DEVICE OP.
 *
 * `victim`     one insert per op, and no CleanEvict -- so ~1.0.  If the DCOH
 *              is set-associative on bits the band pins, it will run out
 *              inside the band and start releasing lines itself, and the
 *              ratio goes to ~2: that is ds §10 item 9's escape hatch, and it
 *              must void the cell rather than be averaged in.
 * `cleanevict` RdShared + CleanEvict, so ~2.0, and SF_EVICTION near zero
 *              because nothing ever reaches 25 ways. */
#define HI_SFB_G14_VICTIM_INS_LO    0.9
#define HI_SFB_G14_VICTIM_INS_HI    1.3
#define HI_SFB_G14_VICTIM_EVICT     0.5   /* SF_EVICTION per device op        */
#define HI_SFB_G14_CE_INS_LO        1.7
#define HI_SFB_G14_CE_INS_HI        2.3
#define HI_SFB_G14_CE_EVICT         0.01
/* THE WIDER LOWER BOUND FOR A DEVICE PROBE ROW (ds §5.3 G14).  On sfb_interD_*
 * the PRQ carries port 1's probe as well as port 0's pressure, so the caller
 * must subtract the same-rep rung-0 PRQ rate before dividing -- and a
 * subtraction of two separately-windowed rates is not exact.  0.7 is the room
 * that leaves.  On sfb_intraC the PRQ carries the pressure alone (pass 5) and
 * the tight bound applies. */
#define HI_SFB_G14_VICTIM_INS_LO_SHARED 0.7

/* Pass this as @evict_per_op when pass 4 did not run at this rung: only the
 * insert-ratio half is then judged (ds §5.3 G14, "pass 4 不在这一档时"). */
#define HI_SFB_G14_EVICT_UNKNOWN    (-1.0)

/**
 * hi_sfb_gate_dev_hist - G14's first half, run at CALIBRATION time.
 *
 * @per_set:  lines of the arena landing in each set of the band, indexed by
 *            the band-relative set number.
 * @nsets:    length of @per_set (the band's K).
 * @min_lines: HI_SFB_G14_SET_MIN.
 *
 * Returns 1 when the arena touches at least one set and EVERY set it touches
 * holds at least @min_lines.  A set the family never reaches is fine -- the
 * arena is simply smaller than the band -- but a set it reaches only a few
 * times is the failure this gate exists for.
 *
 * IT REFUSES, IT DOES NOT DEGRADE.  A band that fails here must change K or
 * the hint (ds §11 item 2) and be re-solved; running it anyway would produce
 * a `victim` line whose victims are partly imaginary, and nothing downstream
 * could tell.
 */
int hi_sfb_gate_dev_hist(const uint32_t *per_set, int nsets, int min_lines);

/**
 * hi_sfb_gate_dev_hist_one - G-B, the `assoc` cell's histogram gate.
 *
 * @per_set: lines of the arena landing in each set, indexed by set number.
 * @nsets:   length of @per_set.
 * @want:    the arena's size, 2^k.
 *
 * G14's first half asks "is every set the arena touches over-subscribed";
 * dcoh_set_assoc asks the opposite question and needs the opposite gate: its
 * family must be ONE host SF set holding EXACTLY the 2^k lines it was solved
 * for (ds §5.3 G-B).  A family that leaked into a second set would put some
 * of the 2^k lines in a different DCOH set as well, and N* would come out as
 * the sum of two sets' capacities wearing one set's name.
 *
 * Returns 1 when exactly one set is touched and it holds exactly @want lines.
 * Like G14's first half it REFUSES rather than degrades: the alternative is a
 * capacity number nobody can attribute.
 */
int hi_sfb_gate_dev_hist_one(const uint32_t *per_set, int nsets, long want);

/**
 * hi_sfb_gate_dev_self - G14's second half, run per `same` cell above rung 0.
 *
 * @rel:             which release this line CLAIMS (victim or cleanevict).
 * @probe_shares_prq: 1 on a device-probe row, where port 1's reads ride the
 *                   same PRQ and @ins_per_s is a baseline-subtracted estimate.
 * @ins_per_s:       CHA X's PRQ TOR_INSERTS rate attributable to the pressure.
 * @evict_per_s:     SF_EVICTION rate at CHA X, or HI_SFB_G14_EVICT_UNKNOWN.
 * @dev_ops_per_s:   port 0's own op rate, from its AR-fire counter.
 *
 * Returns 1 when the measured ratios match the claimed release.  A 0 must set
 * HI_SFB_GATE_PRESS_SELF and the row's press_release must then be written
 * `victim?` -- the question mark is the CSV's way of saying the label is the
 * one that was asked for and not the one that was proven.
 *
 * `assoc` RETURNS 1 UNCONDITIONALLY, and that is not a hole in the gate: that
 * cell claims no release, so there is nothing for this function to disprove.
 * The ratio is the experiment's OUTPUT there (ds §5.2), and it reaches the
 * CSV through dev_ins_per_op like any other cell's.
 */
int hi_sfb_gate_dev_self(hi_sfb_release_t rel, int probe_shares_prq,
                         double ins_per_s, double evict_per_s,
                         double dev_ops_per_s);

/* ---- v2.1's PIN CONSTRUCTION (ds §14): the numbers, and its three gates --- */

/* One host snoop-filter set holds 25 ways on this part (field guide §4.1.5,
 * measured per-set in spr_pa_mapping_and_llc_sf_sharing.md §7.1d).  It is the
 * only constant the pin arithmetic needs: P + N_dev >= HI_SFB_WAYS + 1 is a
 * set with no free way, P + N_dev <= HI_SFB_WAYS is the twin that fits. */
#define HI_SFB_WAYS                 25

/* The DCOH holds at most N* in [4, 8) lines of ONE host SF set
 * (doc/opened_issues/dcoh_set_assoc/README.md).  4 is the largest power of two
 * under that bound, so a family of 4 per set is one the device is measured to
 * keep: every re-read hits inside the DCOH and makes NO host request, which is
 * what makes `pinfit`'s near-zero insert rate a gate rather than a hope. */
#define HI_SFB_N_DEV_MAX            4
/* The `alloc.host` cold-read pool's lines PER SNOOP-FILTER SET -- 65536 lines
 * over the 1024 sets of one set-half (ds 2026-08-21 §3.1's yield table).  It
 * is the density, not the total, that makes the generator what it is: 64 is
 * over the 25 ways, so the pool victimises on every insert.  The
 * mixture-resident line reuses the DENSITY over a K-set band, which is why
 * the number has a name now instead of living inside a 65536. */
#define HI_SFB_ALLOC_LINES_PER_SET  64

/* G16, the twin's threshold: `pinfit` inserts per DEVICE op.  The device's 4
 * lines all fit, so it should re-read them out of its own cache and reach CHA
 * X essentially never.  The wider bound is the device-probe rows', where port
 * 1's own reads ride the same PRQ and the rate is a baseline-subtracted
 * estimate -- the same reason HI_SFB_G14_VICTIM_INS_LO_SHARED is wider. */
#define HI_SFB_G16_INS_MAX          0.02
#define HI_SFB_G16_INS_MAX_SHARED   0.05

/**
 * hi_sfb_gate_dev_hist_exact - G14's first half UNDER THE PIN CONSTRUCTION.
 *
 * @per_set:   lines of the device arena landing in each set, indexed by set.
 * @nsets:     length of @per_set.
 * @k_sets:    the band's K -- how many sets the family must touch.
 * @n_per_set: N_dev, how many lines each of them must hold.
 *
 * IT IS THE OPPOSITE SHAPE OF hi_sfb_gate_dev_hist(), and deliberately so.
 * That gate asks "is every set the arena touches OVER-subscribed" -- the v2
 * construction needed 32+ lines per set so the snoop filter would victimise on
 * its own.  v2.1 does not: the device holds exactly N_dev = 4 per set and the
 * HOST supplies the ways that make the set overflow.  A set with 5 device
 * lines is then over N* and the DCOH starts releasing lines itself, which is
 * the one failure that would make `f_dev` a fiction; a set with 3 is a set
 * where the arithmetic P + N_dev >= 26 no longer holds.  So the histogram must
 * be EXACT on both sides, and it REFUSES rather than degrades.
 *
 * Returns 1 when exactly @k_sets sets are touched and each holds exactly
 * @n_per_set lines.
 */
int hi_sfb_gate_dev_hist_exact(const uint32_t *per_set, int nsets, int k_sets,
                               int n_per_set);

/**
 * hi_sfb_gate_pin_hist - G-P, the PIN LIST's histogram, at calibration time.
 *
 * @per_set:  pin lines landing in each set, indexed by set (the same absolute
 *            set index hi_sfb_gate_dev_hist_exact() is given, so the two can
 *            be compared set by set).
 * @nsets:    length of @per_set.
 * @k_sets:   the band's K.
 * @pin_ways: P, the ways the host is to hold in EVERY one of those sets.
 *
 * Same exactness, same reason: the whole construction is the arithmetic
 * P + N_dev against 25 ways, computed PER SET.  A set that got P-1 pin lines
 * is a set that does not overflow, and its device entries then live forever --
 * a `victim` line with a silent `pinfit` set in it, and nothing downstream
 * could tell.  REFUSES; the fix is a bigger scan pool (--sfb-bytes).
 *
 * Returns 1 when exactly @k_sets sets are touched and each holds exactly
 * @pin_ways lines.
 */
int hi_sfb_gate_pin_hist(const uint32_t *per_set, int nsets, int k_sets,
                         int pin_ways);

/**
 * hi_sfb_gate_pinfit - G16, the twin control proves the pin pool really pins.
 *
 * @dev_ins_per_op:    CHA X's PRQ inserts per device op on the `pinfit` line.
 * @probe_shares_prq:  1 on a device-probe row (the wider bound).
 *
 * THIS IS THE GATE ON THE CONSTRUCTION, not on the mechanism.  `pinfit` puts
 * P + N_dev <= 25 lines in each set, so nothing is ever evicted and the
 * device's re-reads all hit inside the DCOH: CHA X should see almost no
 * inserts from port 0.  If it sees them anyway, one of two things is true --
 * the pin pool is NOT holding P ways (so the set is fuller than the count
 * says), or N* < N_dev (so the DCOH cannot hold 4 lines of one set) -- and in
 * BOTH cases the victim line's victims are not all the device's, so ds §14.6
 * says the victim line of the same run may not be written a bare `victim`
 * either.
 *
 * Returns 1 when the twin is quiet.
 */
int hi_sfb_gate_pinfit(double dev_ins_per_op, int probe_shares_prq);

/**
 * hi_sfb_pin_check - the pin construction's PARAMETER table, checked at parse.
 *
 * @rel:         the requested release.
 * @pin_ways:    P (0 = no pin pool).
 * @arena_lines: the device arena, 2^k0 lines.
 * @band_k:      K, the band's set count.
 * @why/@n:      (may be NULL) receives the reason for a refusal.
 *
 * Everything the construction stands on is arithmetic over four numbers, and
 * all four are known before a single line is allocated -- so getting one wrong
 * must REFUSE at parse time, where the operator's own words can be printed
 * back, rather than produce a clean CSV answering another question:
 *
 *   n_dev = arena_lines / band_k must be a whole number and <= N*'s bound;
 *   `victim` needs P + n_dev >= 26 (no free way, so the SF must choose);
 *   `pinfit` needs P + n_dev <= 25 (everything fits, so it must not);
 *   P > 0 belongs to those two releases only -- a pin pool under any other
 *   label would put a second host stream on CHA X unaccounted for.
 *
 * Returns 0 when the combination is legal, -1 otherwise.
 */
int hi_sfb_pin_check(hi_sfb_release_t rel, int pin_ways, long arena_lines,
                     int band_k, char *why, size_t n);

/* ---- mixture_pressure (ds 2026-08-26): G22 residency, G23 the 1:1 band ---- *
 *
 * WHY TWO MORE GATES ON A CONSTRUCTION THAT ALREADY HAS FIVE.  v2.1's pin
 * gates all check the HOST side of one snoop-filter set -- P pin ways here,
 * N_dev device lines there, and the arithmetic between them.  Every one of
 * them PASSED on 2026-08-25, and the arena was still not resident in the
 * device: a host SF set is PA[16:6] but a DCOH bucket is PA[6] + PA[8..16],
 * so the 32 ADJACENT sets those gates were counting collapsed into 16 DCOH
 * buckets of 8 lines against W = 4 ways, and the device thrashed
 * (device_cached_not_tracked §12).  Nothing host-side could see it: from the
 * snoop filter's side a thrashing family and a held family put the same 4
 * lines in the same set.
 *
 * So these two gates ask the DEVICE-side question the others cannot:
 *   G23, before launch:  does the family project 1:1 onto DCOH buckets?
 *   G22, in the window:  is the device's own per-op time in the HIT region?
 * They are not redundant.  G23 is arithmetic over the address bits and can be
 * wrong about the hardware (the bucket mask is measured, not published); G22
 * is the hardware's own answer and cannot say WHY it came out that way.
 */

/* G22's threshold, as the device's closed-loop time per op.  Measured on this
 * rig (dcoh_geometry, geometry.json): t_hit = 120 ns, t_cold = 517 ns,
 * t_thrash(owned) = 769 ns.  300 ns sits between the hit region and the
 * nearest miss region with room on both sides -- the pin pool and the poke
 * add interference to a hit (176 ns measured under §12's half-arena), and it
 * is still 200 ns clear of the nearest miss.
 *
 * DO NOT WIDEN IT WHILE READING A RUN.  A t_op that lands between 300 and 500
 * ns is a THIRD state this construction does not model, and the answer to it
 * is a new question, not a looser gate (ds §5.3). */
#define HI_SFB_G22_T_OP_NS      300.0
#define HI_SFB_G22_OPS_MIN      (1e9 / HI_SFB_G22_T_OP_NS)   /* 3.333 Mop/s */

/**
 * hi_sfb_gate_resident - G22, the device family is really in the DCOH.
 *
 * @dev_ops_per_s: port 0's own in-window op rate under --arena-mode serialize.
 *
 * ONLY MEANINGFUL UNDER A CLOSED LOOP.  serialize keeps one request in
 * flight, so the achieved rate IS the inverse of the per-op latency and this
 * gate reads a latency.  Under TGEN_MODE_PRESSURE the rate is whatever cap the
 * rung asked for, hit or miss alike -- ds §3.3, and the reason v2's "the
 * device delivered exactly 10.000 Mop/s" said nothing at all.  The caller is
 * responsible for only calling this on a serialize arena; a rate this function
 * is handed from an open loop would pass for the wrong reason.
 *
 * Returns 1 when the family is resident, 0 when it is not or was not measured.
 */
int hi_sfb_gate_resident(double dev_ops_per_s);

/**
 * hi_sfb_bucket_fold - project a per-SF-set histogram onto DCOH buckets.
 *
 * @per_set/@nsets: the arena family's lines per HOST snoop-filter set, indexed
 *            by absolute set index -- exactly what plat_walk_set_hist() wrote.
 * @allow:     the set-index bits the DEVICE's DCOH indexes on
 *             (HI_LISTS_ALLOW_DCOH on this machine).  Two sets whose indices
 *             agree on these bits are ONE bucket.
 * @fold/@nsets: scratch of @nsets entries, zeroed here.  On return
 *             fold[s & @allow] holds that bucket's line count; the index is
 *             the bucket KEY, not a packed number, so it can be read back
 *             against the set histogram set by set.
 * @nbucket:   receives how many buckets the family touches.
 * @maxcount:  receives the largest bucket's line count.
 *
 * PURE -- it is arithmetic over the map's own bits and nothing else, which is
 * why it can run before a line is allocated.
 *
 * Returns 0, or -1 on a bad argument.
 */
int hi_sfb_bucket_fold(const uint32_t *per_set, int nsets, uint32_t allow,
                       uint32_t *fold, int *nbucket, long *maxcount);

/**
 * hi_sfb_gate_bucket - G23, the band maps 1:1 onto DCOH buckets.
 *
 * @nbucket/@maxcount: hi_sfb_bucket_fold()'s two outputs.
 * @k_buckets: the band's K.  One bucket per set of the band is the whole
 *             point: fewer means two of the band's sets share a bucket.
 * @w_ways:    the DCOH's ways per bucket, HI_SFB_N_DEV_MAX.
 *
 * Returns 1 when the family touches exactly @k_buckets buckets and no bucket
 * holds more than @w_ways lines.
 *
 * THE TWO CONDITIONS CATCH DIFFERENT FAILURES and both are needed.  A
 * collapsed band fails BOTH (16 buckets of 8 where 32 of 4 were asked for); a
 * family that is 1:1 but under-fills fails only the count, and a family that
 * is over W in one bucket while still touching K of them fails only the max.
 */
int hi_sfb_gate_bucket(int nbucket, long maxcount, int k_buckets, int w_ways);

/* ---- the MIXTURE line (ds 2026-08-26-sfb-mixture-line) ------------------- *
 *
 * One cell, TWO alloc generators aimed at the same snoop-filter sets: the
 * 16-core host cold-read pool and the device's port-0 walker.  Everything
 * below is arithmetic over the two rates, and it lives here for the reason
 * every other predicate in this file does -- it can then be pinned by a unit
 * test instead of by a 45-minute campaign.
 */

/* r, the DEVICE's share of the delivered byte rate.  ds §4.1's first
 * campaign; the other two values only get run if the residual is non-zero. */
#define HI_SFB_MIX_RATIO_DEFAULT   0.5
/* G-M1: each half must land within this fraction of its commanded rate. */
#define HI_SFB_MIX_RATE_TOL        0.05
/* G-M2: the ACHIEVED ratio must land within this of r.  An ABSOLUTE band, not
 * a relative one -- r is itself a fraction, and at r = 0.5 a relative band
 * would be twice as wide as at r = 0.25 for no reason anyone could state. */
#define HI_SFB_MIX_RATIO_TOL       0.05

/**
 * hi_sfb_mix_dev_mops - the device half's commanded rate, from the rung and r.
 *
 * @host_gib_s: the rung, which IS the host half's commanded rate in GiB/s.
 * @r:          the device's share of the delivered BYTES, in (0, 1).
 * @out:        receives Mop/s (64 B per op).
 *
 * THE RUNG IS THE HOST HALF'S, NOT THE TOTAL, and that is a deliberate
 * departure from ds §4.1's table.  The additive prediction's host term is an
 * interpolation of the pure host line, and ds §4.1's whole reason for the
 * ladder it picks is that the mixture line's host share should land on rungs
 * that line ALREADY MEASURED -- 0.25 / 0.5 / 1 / 1.5 / 2 / 2.5 GiB/s.  Making
 * the rung the host half delivers exactly that with no rounding, and lets the
 * device half be solved for r rather than quoted from a table whose two
 * columns are in different units (§4.1's own numbers work out to r = 0.482,
 * not 0.5).
 *
 *   bytes_host = host_gib_s x 2^30
 *   bytes_dev  = bytes_host x r / (1 - r)
 *   Mop/s      = bytes_dev / 64 / 1e6
 *
 * Returns 0, or -1 for a bad argument.  @host_gib_s == 0 is legal and gives
 * 0: that is the parked rung, where both generators are off.
 */
int hi_sfb_mix_dev_mops(double host_gib_s, double r, double *out);

/**
 * hi_sfb_gate_mix_rate - G-M1, one half delivered what it was told to.
 *
 * @got / @want: the same quantity in the same unit; @want <= 0 means the rung
 *               is parked and there is nothing to judge (returns 1).
 *
 * Returns 1 when @got is within HI_SFB_MIX_RATE_TOL of @want.
 *
 * BOTH HALVES ARE JUDGED SEPARATELY, and the sum is never judged instead.  The
 * failure this gate exists for is ONE GENERATOR RATE-LIMITING THE OTHER (ds
 * §5.3 `cross_saving`), and a sum can be right while the split is wrong -- if
 * the device fell 20 % short and the host pool ran 20 % over, the total lands
 * on the x the ladder asked for and the cell is a different experiment.
 */
int hi_sfb_gate_mix_rate(double got, double want);

/**
 * hi_sfb_gate_mix_ratio - G-M2, the two halves came out in the designed mix.
 *
 * @bps_host / @bps_dev: the two ACHIEVED byte rates.
 * @r_want:              the commanded r.
 * @r_out:               (may be NULL) receives the achieved r.
 *
 * Returns 1 when |r_achieved - r_want| <= HI_SFB_MIX_RATIO_TOL, and 0 when
 * the two rates sum to nothing (a cell with no pressure at all is not a
 * mixture, whatever its rung says).  The PARKED rung never reaches this: the
 * caller skips it, the same way G-M1 does.
 */
int hi_sfb_gate_mix_ratio(double bps_host, double bps_dev, double r_want,
                          double *r_out);

/**
 * hi_sfb_gate_mix_sets - G-M3, the two arenas really share their sets.
 *
 * @dev_hist / @host_hist: per-set line counts indexed by the SAME absolute set
 *                         index, over the same address map.
 * @nsets:                 length of both.
 * @uncovered:             (may be NULL) receives how many sets the device
 *                         touches that the host arena does not.
 *
 * Returns 1 when the device family touches at least one set and EVERY set it
 * touches also holds host-arena lines.
 *
 * IT IS THE DEFINITION OF THE LINE, NOT A HEALTH CHECK.  "mixture" means two
 * owners' entries in ONE snoop-filter set; a device family that landed in sets
 * the host pool never reaches is two pure lines running side by side, and it
 * would produce a perfectly clean additive result -- the most convincing
 * possible version of the wrong answer, because `additive` is the hypothesis
 * under test.  So it REFUSES the line at calibration rather than marking
 * cells: it is arithmetic over two histograms and needs no traffic at all.
 *
 * THE CONTAINMENT IS ONE-WAY on purpose.  The host arena is 65536 lines over
 * 1024 sets and the device family is 8192 over the same 1024 (ds §3.1), so the
 * host side may legitimately reach sets the device does not; what may not
 * happen is a device set with no host lines in it.
 */
int hi_sfb_gate_mix_sets(const uint32_t *dev_hist, const uint32_t *host_hist,
                         int nsets, int *uncovered);

/* ---- the MIXTURE-RESIDENT line (ds 2026-08-26-sfb-mixture-resident) ------ *
 *
 * The v1 line above put a THRASHING device family beside the host pool, so
 * the snoop filter was never asked to choose between two owners and the whole
 * campaign priced nothing (that ds's §-1).  This one makes the family fit --
 * N_dev = 4 per set, 1:1 onto DCOH buckets -- so the only way it loses a line
 * is the host's insert taking it.
 *
 * EVERY DEVICE-SIDE NUMBER ON THIS LINE COMES OUT OF ONE READING, t_op.  CHA
 * X's four PRQ counters read exactly 0 for port 0 on this rig (the zero-PRQ
 * anomaly, mixture_pressure ds §10) and SF_EVICTION does not carry the
 * device's re-inserts either, so there is no host-side witness to the
 * back-invalidation rate.  What is left is the closed loop itself: under
 * serialize the device's time per op says what fraction of its ops missed,
 * and on a family that fits, a miss is a re-fetch of a line something took. */

/* G-R3's tolerance on the host half's delivered rate, arm against arm. */
#define HI_SFB_MIXRES_HOST_TOL   0.05
/* G-R2: the `nonres` arm's own self-witness.  Its family is 4x the ways per
 * bucket, so its t_op must land in the THRASH region -- well above t_cold, and
 * far above G22's 300 ns hit bound.  600 ns sits between the two measured
 * regions (t_cold 517, t_thrash 769) with room on both sides, and it is a
 * FLOOR, not a band: an arm that reads even slower is thrashing harder, which
 * is what it was built to do. */
#define HI_SFB_MIXRES_THRASH_NS  600.0
/* G-R4: the device must still be ISSUING when the PMON shutter closes.
 *
 * WHY THIS IS A GATE AND NOT AN ASSUMPTION.  A serialize leg has a finite
 * TIMES (2^24 - 2^k), so a fast device empties it early -- MEASURED on the
 * resident arm's rung-0 cell, 2026-08-27: 14.28 M ops at 120 ns/op is 1.714 s
 * of issuing inside a 6.000 s device phase, while the shutter is 1.001 s.
 * The shutter sits inside that busy stretch and the reading is sound; a
 * FASTER device, a longer window, or a smaller family could move the end of
 * the busy stretch in front of the shutter's close, and then sf_evict_per_s
 * (counted over the whole shutter) would be divided into a device rate that
 * stopped partway.  The margin covers the launch-to-shutter offset. */
#define HI_SFB_MIXRES_BUSY_MARGIN_S  0.2

/**
 * hi_sfb_miss_frac - the share of the device's ops that missed.
 *
 * @t_op_ns:   the closed-loop time per op, over the time port 0 was ISSUING.
 * @t_hit_ns:  the DCOH's hit time for this hint (dcoh_geometry's t_hit).
 * @t_cold_ns: its miss time with no self-eviction to pay for (t_cold).
 * @out:       receives the fraction, CLAMPED to [0, 1].
 *
 * A LINEAR MIX OF TWO MEASURED TIMES, and it is only that.  It assumes every
 * op is either a clean hit or a clean cold miss, which is exactly true on a
 * family that FITS (it never pays t_thrash, having no self-eviction to do) and
 * false on one that does not -- so it belongs to the `resident` arm and is
 * written unjudged on the others.  The clamp is what keeps a t_op a few ns
 * under t_hit (a warmer-than-calibration hit) from reading as a negative miss
 * rate rather than as zero.
 *
 * Returns 0, or -1 if the two reference times are not ordered t_hit < t_cold.
 */
int hi_sfb_miss_frac(double t_op_ns, double t_hit_ns, double t_cold_ns,
                     double *out);

/**
 * hi_sfb_f_dev_lb - the device's LOWER-BOUND share of SF X's victims.
 *
 * @dev_miss_per_s:  the device's miss rate = its back-invalidation rate.
 * @sf_evict_per_s:  CHA X's SF_EVICTION rate (pass 4), which is the host
 *                   pool's own victims and does not include the device's.
 * @out:             receives the share.
 *
 * A BOUND, NOT A MEASUREMENT, in two directions at once.  The numerator is a
 * lower bound on the device's evictions (a device line taken and not yet
 * walked back to has not shown up as a miss yet), and the denominator is the
 * host's count from a counter that has been measured NOT to see the device's
 * share.  Both push the answer down, which is the direction a bound may err.
 *
 * Returns 0, or -1 when either rate is negative or both are zero -- in which
 * case the caller must leave the column EMPTY, not write 0.
 */
int hi_sfb_f_dev_lb(double dev_miss_per_s, double sf_evict_per_s, double *out);

/**
 * hi_sfb_c_dev - what one device victim costs CHA X's TOR, in ns.
 *
 * @occ_arm / @occ_ref: TOR_OCCUPANCY.IA / TOR_INSERTS.IA on this arm and on
 *                      the same rung's `host_only` arm.  UNCORE CYCLES per
 *                      insert -- the caller converts, it is not this
 *                      function's business what the uncore ratio is.
 * @ins_per_s:          CHA X's insert rate on this arm.
 * @dev_miss_per_s:     the device's victim rate.
 * @out:                receives ns of extra TOR residency per device victim.
 *
 * THE PRICE IS NOT IN THE INSERTER'S LATENCY (sf_evict_ack, closed): the host
 * load that evicts a device entry pays -1 ns [-1, +1] while CHA X's own TOR
 * entry stays busy ~300 ns longer.  So a flat bystander p50 across the arms is
 * the EXPECTED result and not evidence of "no cost"; this is where the cost
 * would show if it exists.
 *
 * Returns 0, or -1 on a non-positive device rate.
 */
int hi_sfb_c_dev(double occ_arm, double occ_ref, double ins_per_s,
                 double dev_miss_per_s, double *out);

/**
 * hi_sfb_gate_mixres_host - G-R3, the host half held its rate across arms.
 *
 * @bps_arm / @bps_ref: the host pool's achieved byte rate on this arm and on
 *                      the same (rep, rung)'s `host_only` arm.
 *
 * Returns 1 when they agree within HI_SFB_MIXRES_HOST_TOL, and 1 when there is
 * no reference yet (the `host_only` arm itself, and any cell whose reference
 * was not collected) -- an ungathered baseline is not a failure of this cell.
 */
int hi_sfb_gate_mixres_host(double bps_arm, double bps_ref);

/* ---- the frozen CSV schema (§7) ----------------------------------------- */

/* SCHEMA 4 = schema 3's columns, in order, plus this experiment's.  A SECOND
 * HEADER rather than appended columns, for the reason hi_plan.h's schema-3
 * note gives: schema_version is column 0 exactly so a reader can tell which
 * column set it is holding, and an sfb row's `press_mode` is CONSTANT
 * (`unrel`) where a schema-3 row's is an axis.
 *
 * EVERY COLUMN THAT WAS NOT MEASURED IS EMPTY, NEVER 0.  A cell runs ONE PMON
 * pass, so at most one pass's four counters are real in any row and the other
 * three passes' columns are blank -- a measured 0 there would say the counter
 * fired zero times, which is a different claim from "this row did not program
 * that counter". */
#define HI_SCHEMA4_VERSION 4
#define HI_CSV4_HEADER \
    "schema_version,run_id,row,rep,cell_seq," \
    "press_mode,press_op,press_target_gib_s,press_achieved_gib_s,press_stall_frac," \
    "press_cover,press_cover_analytic," \
    "holder_mode,holder_cores,holder_share_kib,holder_late_blocks,holder_covered_lines," \
    "probe_samples,probe_dropped,probe_achieved_gib_s," \
    "solo_p50_ns,solo_p95_ns," \
    "co_p50_ns,co_p25_ns,co_p75_ns,co_p95_ns,co_p99_ns,co_mean_ns," \
    "rec_p50_ns,delta_p50_ns," \
    "fwd_per_hop,fwd_frac_fwd,fwd_frac_none,fwd_frac_dram," \
    "vcore_set,vcore_e0,vcore_e1,vcore_e2,vcore_e3," \
    "cha_group,s0_e0,s0_e1,s0_e2,s0_e3,s1_e0,s1_e1,s1_e2,s1_e3," \
    "imc_rd_gib,imc_wr_gib,imc_cas_rd_per_op,imc_cas_rd_per_swept," \
    "extent_used_frac,pf_0x1a4,gate_flags," \
    "press_late_blocks,press_dup_lines," \
    "press_sf,press_owner,cha_rel,cha_x,cha_x_req,cha_y," \
    "set_half_probe,set_half_press," \
    "ring_lines,ring_block,list_purity_min,list_calib_s," \
    "chaX_ins_per_s,chaX_rej_per_ins,chaX_occ_per_ins," \
    "chaXreq_ins_per_s,chaXreq_rej_per_ins,chaXreq_occ_per_ins," \
    "chaY_ins_per_s," \
    "rej_sf_victim_per_ins,rej_way_per_ins,rej_pa_match_per_ins,rej_any0_per_ins," \
    "rej_ad_req_per_ins,rej_ak_per_ins,rej_iv_per_ins,rd_no_credit_per_ins," \
    "sf_evict_per_s,sf_hit_per_ins,dir_lookup_per_ins,dir_update_per_ins," \
    "pmon_pass," \
    "walk_p1_base,walk_p1_m,walk_p0_base,walk_p0_m,walk_shadow_ok,walk_acc_ok," \
    "press_release,same_set_k\n"

/* SCHEMA 5 = schema 4 with the v2 axis (ds §7).  TWO changes and no more, so
 * that extract_sfb.py can hold both shapes at once and a v1 run keeps its
 * meaning:
 *
 *   1. `press_owner` is RENAMED `victim_owner`, in place.  Its values are now
 *      `host` / `dev`; a `fwd` row fills it too, where it names the requester
 *      rather than a victim's owner.
 *   2. Six columns are APPENDED.  press_site and press_hint carry the two
 *      facts v1's one word used to conflate plus the device's CXL.cache
 *      intent; arena_lines / arena_band_k say how big the pressure's footprint
 *      was and how tightly it was packed, which is what makes the two
 *      `alloc(victim)` lines comparable at all (ds §3.1); and
 *      press_holder_late_blocks / dev_ops_per_s are G15's and G14's raw terms.
 *
 * THE APPEND IS AT THE END, AFTER same_set_k, and not next to press_release
 * where §7's prose puts it -- §7's own column listing is the authority and it
 * appends.  A reader keyed on column NAMES does not care; a reader keyed on
 * position would, which is why schema_version is column 0.
 *
 * EVERY COLUMN THAT WAS NOT MEASURED IS STILL EMPTY, NEVER 0.  press_hint is
 * empty on a host line, press_holder_late_blocks on anything but `fwd.dev`,
 * dev_ops_per_s on anything but a device pressure above rung 0. */
#define HI_SCHEMA5_VERSION 5
#define HI_CSV5_HEADER \
    "schema_version,run_id,row,rep,cell_seq," \
    "press_mode,press_op,press_target_gib_s,press_achieved_gib_s,press_stall_frac," \
    "press_cover,press_cover_analytic," \
    "holder_mode,holder_cores,holder_share_kib,holder_late_blocks,holder_covered_lines," \
    "probe_samples,probe_dropped,probe_achieved_gib_s," \
    "solo_p50_ns,solo_p95_ns," \
    "co_p50_ns,co_p25_ns,co_p75_ns,co_p95_ns,co_p99_ns,co_mean_ns," \
    "rec_p50_ns,delta_p50_ns," \
    "fwd_per_hop,fwd_frac_fwd,fwd_frac_none,fwd_frac_dram," \
    "vcore_set,vcore_e0,vcore_e1,vcore_e2,vcore_e3," \
    "cha_group,s0_e0,s0_e1,s0_e2,s0_e3,s1_e0,s1_e1,s1_e2,s1_e3," \
    "imc_rd_gib,imc_wr_gib,imc_cas_rd_per_op,imc_cas_rd_per_swept," \
    "extent_used_frac,pf_0x1a4,gate_flags," \
    "press_late_blocks,press_dup_lines," \
    "press_sf,victim_owner,cha_rel,cha_x,cha_x_req,cha_y," \
    "set_half_probe,set_half_press," \
    "ring_lines,ring_block,list_purity_min,list_calib_s," \
    "chaX_ins_per_s,chaX_rej_per_ins,chaX_occ_per_ins," \
    "chaXreq_ins_per_s,chaXreq_rej_per_ins,chaXreq_occ_per_ins," \
    "chaY_ins_per_s," \
    "rej_sf_victim_per_ins,rej_way_per_ins,rej_pa_match_per_ins,rej_any0_per_ins," \
    "rej_ad_req_per_ins,rej_ak_per_ins,rej_iv_per_ins,rd_no_credit_per_ins," \
    "sf_evict_per_s,sf_hit_per_ins,dir_lookup_per_ins,dir_update_per_ins," \
    "pmon_pass," \
    "walk_p1_base,walk_p1_m,walk_p0_base,walk_p0_m,walk_shadow_ok,walk_acc_ok," \
    "press_release,same_set_k," \
    "press_site,press_hint,arena_lines,arena_band_k," \
    "press_holder_late_blocks,dev_ops_per_s\n"

/* SCHEMA 6 = schema 5 with FIVE COLUMNS APPENDED (ds §14.8), and schema 5's
 * 103 are untouched, in place, to the letter.  A run without a pin pool still
 * emits schema 5, so every v2 line keeps its exact shape; extract_sfb.py reads
 * both and fills these five with the empty string on a schema-5 row.
 *
 *   pin_ways        P.  It is part of the LINE KEY, together with
 *                   press_release: `victim` (22) and `pinfit` (21) are two
 *                   lines of the figure that differ by one line per set.
 *   pin_lines       P x K, the pool's whole footprint -- the number G-P
 *                   gated, so the CSV carries what was checked.
 *   pin_gib_s       the commanded consumer rate, constant for a run.
 *   pin_rfo_per_s   the ACHIEVED one, in RFOs per second (consumer stores plus
 *                   holder writes): G17's term, and the x axis of the
 *                   pin-rate smoke that picks pin_gib_s in the first place.
 *   f_dev           the share of this cell's SF victims that were the
 *                   DEVICE'S, = device PRQ inserts / SF_EVICTION.  Pass 4
 *                   only; EMPTY where either term is missing, never 0.
 */
#define HI_SCHEMA6_VERSION 6
/* The body is a macro of its own so schema 7 can append to schema 6 WITHOUT
 * a second copy of 108 column names -- two copies is how the emitter and the
 * header drift apart. */
#define HI_CSV6_HEADER_BODY \
    "schema_version,run_id,row,rep,cell_seq," \
    "press_mode,press_op,press_target_gib_s,press_achieved_gib_s,press_stall_frac," \
    "press_cover,press_cover_analytic," \
    "holder_mode,holder_cores,holder_share_kib,holder_late_blocks,holder_covered_lines," \
    "probe_samples,probe_dropped,probe_achieved_gib_s," \
    "solo_p50_ns,solo_p95_ns," \
    "co_p50_ns,co_p25_ns,co_p75_ns,co_p95_ns,co_p99_ns,co_mean_ns," \
    "rec_p50_ns,delta_p50_ns," \
    "fwd_per_hop,fwd_frac_fwd,fwd_frac_none,fwd_frac_dram," \
    "vcore_set,vcore_e0,vcore_e1,vcore_e2,vcore_e3," \
    "cha_group,s0_e0,s0_e1,s0_e2,s0_e3,s1_e0,s1_e1,s1_e2,s1_e3," \
    "imc_rd_gib,imc_wr_gib,imc_cas_rd_per_op,imc_cas_rd_per_swept," \
    "extent_used_frac,pf_0x1a4,gate_flags," \
    "press_late_blocks,press_dup_lines," \
    "press_sf,victim_owner,cha_rel,cha_x,cha_x_req,cha_y," \
    "set_half_probe,set_half_press," \
    "ring_lines,ring_block,list_purity_min,list_calib_s," \
    "chaX_ins_per_s,chaX_rej_per_ins,chaX_occ_per_ins," \
    "chaXreq_ins_per_s,chaXreq_rej_per_ins,chaXreq_occ_per_ins," \
    "chaY_ins_per_s," \
    "rej_sf_victim_per_ins,rej_way_per_ins,rej_pa_match_per_ins,rej_any0_per_ins," \
    "rej_ad_req_per_ins,rej_ak_per_ins,rej_iv_per_ins,rd_no_credit_per_ins," \
    "sf_evict_per_s,sf_hit_per_ins,dir_lookup_per_ins,dir_update_per_ins," \
    "pmon_pass," \
    "walk_p1_base,walk_p1_m,walk_p0_base,walk_p0_m,walk_shadow_ok,walk_acc_ok," \
    "press_release,same_set_k," \
    "press_site,press_hint,arena_lines,arena_band_k," \
    "press_holder_late_blocks,dev_ops_per_s," \
    "pin_ways,pin_lines,pin_gib_s,pin_rfo_per_s,f_dev"
/* The BODY carries no trailing comma and no newline: whoever appends owns the
 * separator, which is what keeps a schema-N header from silently gaining an
 * empty last column. */
#define HI_CSV6_HEADER HI_CSV6_HEADER_BODY "\n"

/* SCHEMA 7 = schema 6 with THREE columns appended (ds §14.11 item 19), and
 * nothing before them moved.  Only a run with --clst emits it.
 *
 *   dev_snpinv_per_s   HOST -> DEVICE invalidations of the device family, per
 *                      second: CLST beats whose IP-cache state went
 *                      valid -> I with src = host.  THIS IS THE ONE COLUMN
 *                      THAT SEES A BACK-INVALIDATION.  Every host-side counter
 *                      on this row watches for the device's RE-FETCH instead,
 *                      and a re-fetch never happens if the device was not
 *                      invalidated -- so a host-side zero cannot tell "the
 *                      filter did not evict it" from "it did and the device
 *                      did not notice".  This column can.
 *   clst_h2d_per_s     the monitor's raw H2D snoop count over the same window,
 *                      kept beside it because the two disagreeing is itself a
 *                      reading (the count register was blind for an entire era
 *                      while the state-change beats were not).
 *   clst_ok            G18: did the monitor prove it can see one, on this run?
 *                      1 = a host store to a device-held line moved the
 *                      counter.  0 = it did not, and then every zero in the
 *                      column above is VOID, not negative.
 */
#define HI_SCHEMA7_VERSION 7
/* Same reason schema 6 has a BODY macro: schema 8 appends to this and two
 * copies of the column list is how the emitter and the header drift apart. */
#define HI_CSV7_HEADER_BODY \
    HI_CSV6_HEADER_BODY \
    ",dev_snpinv_per_s,clst_h2d_per_s,clst_ok"
#define HI_CSV7_HEADER HI_CSV7_HEADER_BODY "\n"

/* SCHEMA 8 = schema 7 with FIVE COLUMNS APPENDED (mixture line ds §7), and
 * everything before them is untouched, in place, to the letter.  Only a
 * `--victim-owner mix` run emits it.
 *
 * THE ds CALLS THIS SCHEMA 7 AND IT CANNOT BE: 7 was taken by the --clst
 * columns above (2026-08-26, the same day).  The five columns are what §7
 * asks for, in §7's order, appended after the clst three -- which a mixture
 * run leaves EMPTY, because ds §9 item 4 forbids --clst there (the
 * CLST/PRESSURE interlock would run the whole cell with zero device ops).
 *
 *   mix_ratio               r, the DEVICE's share of the delivered byte rate.
 *                           A parameter, not a measurement: `r_achieved` is
 *                           the measured one and it is derived by the reader
 *                           from the two byte-rate columns below, so the CSV
 *                           carries the terms rather than the quotient.
 *   mix_host_gib_s          the host half's COMMANDED rate (the ladder's rung).
 *   mix_dev_mops            the device half's COMMANDED rate, derived from the
 *                           rung and r by hi_sfb_mix_dev_mops().
 *   press_bytes_per_s_host  the host half's ACHIEVED byte rate.
 *   press_bytes_per_s_dev   the device half's, = dev_ops_per_s x 64.
 *
 * press_achieved_gib_s (schema 4, column 9) carries the SUM of the two, so
 * the figure's x axis needs no new column and a mixture line lands on the
 * same axis as the two pure lines it is compared against (ds §3.2). */
#define HI_SCHEMA8_VERSION 8
/* Same reason schemas 6 and 7 have BODY macros: schema 9 appends to this. */
#define HI_CSV8_HEADER_BODY \
    HI_CSV7_HEADER_BODY \
    ",mix_ratio,mix_host_gib_s,mix_dev_mops," \
    "press_bytes_per_s_host,press_bytes_per_s_dev"
#define HI_CSV8_HEADER HI_CSV8_HEADER_BODY "\n"

/* SCHEMA 9 = schema 8 with SIX COLUMNS APPENDED (mixture-resident ds §7), and
 * everything before them untouched.  Only a `--victim-owner mix` run with
 * `--mix-arm` emits it; schema 8's `mix_ratio` / `mix_dev_mops` then go out
 * EMPTY, because this line has neither an r nor a commanded device rate --
 * the device runs closed-loop and its rate is a reading.
 *
 *   mix_arm           host_only | resident | nonres (hi_sfb_mix_arm_t).
 *   arena_band_bits   the set-index mask the band was allowed to vary over.
 *                     2045 = 0x7fd = this machine's DCOH-safe value, so the
 *                     band is 1:1 onto buckets.  In the CSV because G23's
 *                     verdict is only readable next to what was PROMISED.
 *   dev_t_op_ns       port 0's closed-loop time per op, over the time it was
 *                     ISSUING (hi_dev's p0_busy_s, not the window -- ds §5.1
 *                     and mixture_pressure ds §5.3).  EMPTY when the device
 *                     was parked or the leg did not run out.
 *   dev_miss_frac     (t_op - t_hit) / (t_cold - t_hit), clamped to [0, 1]:
 *                     the share of the device's ops that missed.  On the
 *                     `resident` arm a miss IS a re-fetch of a line the host
 *                     took, which is why this column is the back-invalidation
 *                     rate's only witness on this rig (CHA X's PRQ counters
 *                     read 0 for port 0 -- ds §10 item 4).
 *   dev_miss_per_s    dev_miss_frac x the device's op rate.
 *   f_dev_lb          dev_miss_per_s / (dev_miss_per_s + sf_evict_per_s): a
 *                     LOWER BOUND on the share of SF X's victims that fell on
 *                     the device.  EMPTY, never 0, where either rate is
 *                     missing -- a 0 would claim a measurement this cell did
 *                     not make.
 */
#define HI_SCHEMA9_VERSION 9
#define HI_CSV9_HEADER \
    HI_CSV8_HEADER_BODY \
    ",mix_arm,arena_band_bits,dev_t_op_ns," \
    "dev_miss_frac,dev_miss_per_s,f_dev_lb\n"

/* The literal a G14 failure writes into press_release.  The label is what was
 * ASKED FOR; the question mark says it was not proven, and extract_sfb.py
 * carries it through verbatim rather than normalising it away. */
#define HI_SFB_RELEASE_UNPROVEN "victim?"
/* The same for G16 on the twin line: the run DID drive `pinfit`, and the
 * reader has to see both that intent and that the pin pool was not shown to
 * hold its ways. */
#define HI_SFB_PINFIT_UNPROVEN  "pinfit?"

/* Number of columns in each frozen header, so the emitter and the header
 * cannot drift apart without the unit test noticing. */
int hi_sfb_csv4_columns(void);
int hi_sfb_csv5_columns(void);
int hi_sfb_csv6_columns(void);
int hi_sfb_csv7_columns(void);
int hi_sfb_csv8_columns(void);
int hi_sfb_csv9_columns(void);

#endif /* HI_SFB_H */
