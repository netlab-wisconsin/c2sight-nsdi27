/**
 * File: src/experiments/dram_rw_bwlat/rw_plan.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md
 *                §2, §3.1, §4, §5, §7.
 *   Execution plan: doc/specs/2026-08-31-dram-bwlat-path2-path4-plan.zh.md
 *                Task 1.
 *
 *   THE ONE AXIS THIS EXPERIMENT ADDS, AND NOTHING ELSE. Everything about the
 *   four probe paths, the two IMC relations, the common CHA set, the rate
 *   ladder, the eleven gate bits and the 89-column row is db_plan.h's, LINKED
 *   and reused verbatim (ds §1: this is a twin document, not a new
 *   methodology). What lives here is:
 *
 *       traffic_dir  = {read, write}   the pressure's media direction
 *       figure       = {path2, path4}  which home socket, i.e. which two paths
 *       line_id      = "<path>-<same|diff>"   the four lines of one figure
 *       G_TOPOLOGY   the pressure really ran on the figure's home socket
 *       G_MEDIA_DIR  x really came from the selected direction's net CAS
 *       cha_witness  which CHA vector the placement gates are allowed to
 *                    judge -- the read arm's measured one, or, on the write
 *                    arm where a full-line store reads no directory at all,
 *                    the pool's planned one (see rw_cha_witness)
 *
 *   A SET GATE BIT MEANS THE GATE FAILED, same as db_plan.h / gd_plan.h. A
 *   clean cell writes gate_flags = 0.
 *
 *   `figure` IS THE HOME SOCKET UNDER ANOTHER NAME. db_path_home_socket()
 *   already returns 1 for IntraC/InterD and 0 for InterC/InterCD, and the
 *   pressure pool is ALWAYS pinned to the home socket (ds §3.1). So
 *   rw_fig_of_path() is a projection of the existing table, not a second
 *   table that can drift from it -- which is exactly the failure the
 *   predecessor's seven-row `rw_row_t` produced.
 *
 *   THE PROBE IS A COLD READ IN ALL FOUR FIGURES. traffic_dir names what the
 *   PRESSURE does. The write panel's y is still added cold-read latency
 *   (ds §10 blind spot 1); nothing here switches the probe's opcode, and
 *   rw_probe_opcode() deliberately does not take a direction.
 *
 *   THE SCHEMA IS FROZEN AND SELF-IDENTIFYING. Two columns carry the identity:
 *   `experiment` == RW_EXPERIMENT_ID and `rw_schema_version` == 4. The
 *   2026-08-31 wrong-design campaign (ds §11) wrote neither column, so its
 *   files fail the reducer's check on absence rather than on a version
 *   comparison it could win. Adding or reordering a column is a schema bump
 *   (RW_SCHEMA_VERSION), not an edit --
 *   python/experiments/dram_rw_bwlat/reduce_dram_rw_bwlat.py mirrors both.
 */

#ifndef RW_PLAN_H
#define RW_PLAN_H

#include <stddef.h>
#include <stdint.h>

#include "../cha_imc_bottleneck/gd_pmon.h"
#include "../dram_bwlat/db_plan.h"

/* The experiment identity, written into every row and demanded by the
 * reducer. It changes when the DESIGN changes, not when a column is added --
 * that is what rw_schema_version is for. */
#define RW_EXPERIMENT_ID "dram_rw_bwlat.p24.v4"

/* v5 2026-09-01 (ds rev 2): the `probe_dir` axis. THE EXPERIMENT ID MOVED TOO,
 * v3 -> v4, and that is the point rather than an oversight.
 *
 * A schema bump alone would not have been safe here. In v3/schema-4 the column
 * `traffic_dir` named the PRESSURE's direction, and there was no probe
 * direction because the probe was always a cold read. A reducer that accepted
 * a schema-4 row into a rev-2 panel would have to invent `probe_dir` for it,
 * and the only value it could invent is `read` -- which is TRUE of the data
 * and yet puts rev-1 points, taken under a different x correction (no
 * probe-own-CAS subtraction, ds §5.5) and a different pass set, onto a rev-2
 * curve. So the DESIGN changed, the id changed with it, and the reducer
 * refuses `p24.v3` on the id before it ever looks at the number.
 *
 * v4 (schema 4) added `pressure_cha_planned` / `cha_witness` after the Phase-0
 * smoke measured what the write arm's CHA witness is actually worth (see the
 * note above rw_cha_witness). v3 was the methodology reset (ds §11) and never
 * carried a formal cell. v1/v2 belong to the withdrawn design and carry no
 * `experiment` column at all, so they fail on absence rather than on a version
 * comparison they could win. */
#define RW_SCHEMA_VERSION 5

/* ---- ONE direction type, TWO independent axes (ds rev 2 §2) -------------
 *
 * `rw_dir_t` is just "read or write". WHICH THING it describes is carried by
 * the parameter name at every use site, and the two are independent:
 *
 *     probe_dir     the direction of the ONE access being timed
 *     pressure_dir  the direction of the background media traffic
 *
 * rev 1 had a single axis called `traffic_dir` that was used to mean both
 * "what the pressure does" and "which figure this is". That is the ambiguity
 * this revision exists to remove, so THERE IS NO `traffic_dir` ANYWHERE in
 * this header, in the CSV, or in the CLI. If you find yourself reaching for a
 * variable called `dir`, you have already lost track of which axis you are on
 * -- name it `pdir` or `sdir`.
 *
 * ds §5.4 is the table of which measured quantity follows which axis. Getting
 * it wrong is silent: it produces a perfectly smooth, perfectly wrong curve.
 */

typedef enum {
    RW_DIR_READ  = 0,
    RW_DIR_WRITE = 1,
    RW_DIR_N     = 2
} rw_dir_t;

/* "read" / "write"; "?" on a bad enum. The CLI token, the CSV value and the
 * panel-file infix are all this one string. */
const char *rw_dir_name(rw_dir_t d);
/* Case-insensitive parse. Returns 0 / -1. */
int         rw_dir_parse(const char *s, rw_dir_t *out);
/* "scatter_read" / "nt_store" -- the CSV `pressure_opcode` value. TAKES THE
 * PRESSURE DIRECTION. */
const char *rw_press_opcode(rw_dir_t pressure_dir);
/* "imc_cas_rd" / "imc_cas_wr" -- the CSV `x_witness` value, i.e. WHICH counter
 * fed pressure_dram_gbps. TAKES THE PRESSURE DIRECTION (ds §5.4: the x axis
 * follows the pressure, never the probe). There is no soft-x here. */
const char *rw_x_witness(rw_dir_t pressure_dir);

/* ---- the four probes (ds §2.2) ------------------------------------------
 *
 * A probe is fully determined by (probe_dir, probe_path): the path says host
 * core or CXL device, the direction says read or write. These three functions
 * are the ONLY place the resulting opcode / completion / seed-state strings
 * are spelled, so the CSV, the manifest, the gates and the caption cannot
 * disagree about what was run.
 */

/**
 * rw_probe_opcode - the opcode this probe REQUESTS, as a frozen string.
 *
 *   host  read   "load"                dependent chase
 *   host  write  "clflush_writeback"   a dirty line forced back to memory
 *   dev   read   "RdCurr"              TGEN_HINT_RD_NC, non-allocating
 *   dev   write  "WOWrInvF"            TGEN_HINT_WR_NC on a FULL line
 *
 * IT IS NEVER "WrCur", AND THAT IS A MEASURED FACT ABOUT THIS RIG, NOT A
 * PREFERENCE. `WrCur` is a CXL 3.0 D2H opcode; this is a CXL 1.1/2.0 R-Tile
 * IP. The CAFU never selects an opcode -- it drives a 4-bit intent on
 * a{r,w}user[3:0] and the vendor DCOH translates it -- and all three write
 * intents are already mapped (0000 -> WOWrInvF/WOWrInv, 0001 ->
 * RdOwnNoData/RdOwn, 0010 -> ItoMWr/WrInv). doc/fpga_spec.md §4.7 lists
 * `WrCur` under "CXL 3.0 D2H opcodes that are NOT reachable", and
 * traffic_generator_engine.sv:838 forwards cache_hint to axi_awuser with no
 * encoder in between. So no capture can ever observe it, and adding the name
 * here would only mislabel a real `WOWrInvF` on the wire. The experiment owner
 * approved `WOWrInvF` as the named fallback on 2026-09-01 on exactly the
 * condition that every artifact says `WOWrInvF`. tests/unit/rw_plan_test.c
 * asserts the string is absent. PURE.
 */
const char *rw_probe_opcode(rw_dir_t probe_dir, db_path_t p);

/**
 * rw_probe_completion - where the timer stops, as a frozen string.
 *
 *   "dependent_load"      the load returned and the next address is known
 *   "clflush_mfence"      CLFLUSH plus the MFENCE that waits for it
 *   "rdcurr_data"         the device's read task reported SUCCESS with data
 *   "wowrinvf_barrier"    the write AND the following Write-Barrier ext-op
 *
 * THE HOST BOUNDARY NAMES ITS FENCE, because Phase 0 measured which one is a
 * boundary at all (ds §2.2.3, 2026-09-01): SFENCE left p50 at the 2 ns timer
 * floor while the write CAS stayed at 1.34 per op -- CLFLUSH is posted, and
 * ordering stores is not waiting for one. MFENCE reached 125 ns with the media
 * account unchanged. MFENCE plus a dependent load reached 242 ns but pulled
 * the read CAS from 0.32 to 2.61 per op, so it times a flush AND a refill and
 * would contaminate a write panel with reads.
 *
 * THE DEVICE WRITE BOUNDARY IS NOT THE B RESPONSE. B fires when the DCOH
 * COMMITS the write; the line may still be draining to memory. The trailing
 * barrier stalls the AW pipeline until the write ahead of it actually
 * completes, which is the boundary this experiment claims and publishes.
 * PURE.
 */
const char *rw_probe_completion(rw_dir_t probe_dir, db_path_t p);

/**
 * rw_probe_seed_state - the probe line's state when the timer starts.
 *
 * "dirty_private" for the host write probe -- the one probe that needs state
 * construction -- and "cold" for the other three. The seed itself happens with
 * the shutter CLOSED and the pressure parked (ds §3.2); this string is what
 * lets a reader of one row know that it did. PURE.
 */
const char *rw_probe_seed_state(rw_dir_t probe_dir, db_path_t p);

/* 1 when this probe writes, i.e. when the payload readback, the dirty-state
 * evidence and the write-side completion witness all apply. PURE. */
int rw_probe_is_write(rw_dir_t probe_dir);

/* ---- the four PMON passes (ds §5.2) -------------------------------------
 *
 * THIS EXPERIMENT'S NAME FOR gd_pass_t. gd_pmon's `queue` IS the read-side
 * queue pass, and two other experiments publish that exact string in their
 * frozen `pass_id` columns, so it could not be renamed there. Here it must be
 * called `queue_read`, because a `queue_write` sits beside it and a bare
 * "queue" would not say which. One name per vocabulary; gd_pass_parse()
 * accepts both spellings so a manifest round-trips either way. PURE. */
const char *rw_pass_name(gd_pass_t p);

/**
 * rw_cha_witness - which CHA vector G_CHA_COVER / G_CHA_UNIFORM may judge.
 *
 * "measured" for the read arm, "planned" for the write arm, and the reason is
 * a measurement, not a preference. MEASURED ON 2026-09-01
 * (log/dram_rw_bwlat/phase0_20260901_040438, the eight unpaced cells):
 *
 *     read  arm: net DIR_LOOKUP per pressure op  1.0012 .. 1.0612
 *     write arm: net DIR_LOOKUP per pressure op  0.0010 .. 0.0661
 *
 * A cold read owes exactly one in-memory directory lookup at its home CHA, and
 * the read arm pays it. A FULL-LINE non-temporal store owes none: it overwrites
 * the whole line, so the home never has to learn the old remote state -- it
 * writes a new directory state instead of reading the old one. So on the write
 * arm the per-CHA DIR_LOOKUP census is not a weak witness, it is a census of
 * the AMBIENT: leak came back at 0.481-0.496 (half the socket's lookups landing
 * outside C, which is what "uniform over all 32 CHAs" looks like when C is 16
 * of them) on cells whose selected-direction CAS share on the target
 * controller was 0.912-0.999.
 *
 * The write arm is therefore judged on the PLANNED vector: the exact per-CHA
 * line count of the slice the pool handed out (db_pool_slice_cha_hist). That
 * is a weaker claim -- it proves the address list is uniform over C, not that
 * the traffic was -- and `cha_witness` says so in every row so no reader can
 * confuse the two. What still defends the write arm's placement is
 * G_IMC_TARGET, whose witness IS the selected direction's CAS. PURE.
 */
const char *rw_cha_witness(rw_dir_t d);

/* ---- the two figures (ds §3.1) ------------------------------------------ */

typedef enum {
    RW_FIG_PATH2 = 0,   /* home socket 1: IntraC, InterD                    */
    RW_FIG_PATH4 = 1,   /* home socket 0: InterC, InterCD                   */
    RW_FIG_N     = 2
} rw_fig_t;

/* Exactly four lines per figure: two probe paths x {same, diff}. */
#define RW_PATHS_PER_FIG 2
#define RW_LINES_PER_FIG (RW_PATHS_PER_FIG * DB_IMC_REL_N)

const char *rw_fig_name(rw_fig_t f);        /* "path2" / "path4" / "?"      */
int         rw_fig_parse(const char *s, rw_fig_t *out);

/* The DRAM home socket of a figure: path2 -> 1, path4 -> 0. -1 on a bad enum.
 * This is also the socket the pressure worker pool is pinned to, which is what
 * G_TOPOLOGY checks against the cpus actually used. PURE. */
int rw_fig_home_socket(rw_fig_t f);

/* The figure a probe path belongs to, derived from db_path_home_socket() so
 * the two tables cannot drift. RW_FIG_N on a bad enum. PURE. */
rw_fig_t rw_fig_of_path(db_path_t p);

/* 1 when @p is one of @f's two paths. PURE. */
int rw_path_in_fig(rw_fig_t f, db_path_t p);

/**
 * rw_fig_paths - the figure's two probe paths, in legend order.
 *
 * @out receives RW_PATHS_PER_FIG entries: the host path first, then the
 * device path (IntraC,InterD / InterC,InterCD). Returns the count written, or
 * -1 on a bad argument. PURE.
 */
int rw_fig_paths(rw_fig_t f, db_path_t *out, int max);

/**
 * rw_line_id - one panel line's name, "<path>-<same|diff>".
 *
 * "IntraC-same", "InterCD-diff", ... Exactly four per panel, and the only
 * strings the extractor, the plot scripts and the caption may use.
 *
 * NOTE WHAT IS *NOT* IN IT: neither direction. All eight panels carry the same
 * four line names, because probe_dir and pressure_dir are expressed by the
 * FACET POSITION and never by a colour or a dash pattern (ds §3.1). A line id
 * that encoded a direction would let two panels' legends drift apart. PURE.
 */
const char *rw_line_id(db_path_t p, db_imc_rel_t r, char *buf, size_t n);

/* Exactly eight panels: figure x probe_dir x pressure_dir. */
#define RW_PANEL_N (RW_FIG_N * RW_DIR_N * RW_DIR_N)

/**
 * rw_panel_id - "<figure>_probe_<read|write>_pressure_<read|write>".
 *
 * The panel a row belongs to, written into the CSV as its own column even
 * though the three parts are also there separately. That redundancy is
 * deliberate: the extractor and the plot-time tests facet on ONE string
 * instead of re-deriving the same name in eight places, which is how the two
 * ends of a figure pipeline stop agreeing. Returns @buf. PURE.
 */
const char *rw_panel_id(rw_fig_t f, rw_dir_t probe_dir, rw_dir_t pressure_dir,
                        char *buf, size_t n);

/**
 * rw_cell_id - the logical cell identity,
 *   "<figure>.probe_<dir>.pressure_<dir>.<path>.<rel>.<rate>.r<rep>".
 *
 * BOTH DIRECTIONS ARE SPELLED OUT WITH THEIR AXIS NAME. rev 1's id had one
 * bare `<dir>` field; with two axes an unlabelled pair would be a coin flip
 * for anyone reading a log line. Every counter pass of one cell shares this
 * id, and `pass_id` is what separates them. Returns @buf. PURE.
 */
const char *rw_cell_id(rw_fig_t f, rw_dir_t probe_dir, rw_dir_t pressure_dir,
                       db_path_t p, db_imc_rel_t r,
                       const char *rate_level, int rep, char *buf, size_t n);

/* ---- cell order (ds §4 Phase 2) ----------------------------------------- */

/**
 * rw_order_shuffle - a seeded permutation of the
 * (probe_dir x pressure_dir x probe_path x imc_rel x rate) product for ONE
 * repetition.
 *
 * Built on db_order_shuffle() by folding (probe_dir, pressure_dir, path) into
 * its first axis, so there is one Fisher-Yates in the tree, not two. Each
 * entry encodes
 *
 *     combo = (pdir * @nsdir + sdir) * @npath + path
 *     code  = (combo * @nrel + rel) * @nrate + rate
 *
 * Returns the number written, or -1 when @max is too small. This orders CELLS;
 * the five windows inside one cell are never split, and the physical passes of
 * one cell run back to back so their pass-match anchors are comparable. PURE.
 */
int rw_order_shuffle(int npdir, int nsdir, int npath, int nrel, int nrate,
                     int rep, uint64_t seed, int *out, int max);

/* Decode one entry of rw_order_shuffle(). All five outputs may be NULL. PURE. */
void rw_order_decode(int code, int nsdir, int npath, int nrel, int nrate,
                     int *pdir, int *sdir, int *path, int *rel, int *rate);

/* ---- the two gate bits this experiment adds (ds §5.2) ------------------- */

/* db_plan.h owns 0x001..0x400 and DB_G_ALL == 0x7ff. */
#define RW_G_TOPOLOGY   0x0800u  /* pressure cpus / probe path vs the figure  */
#define RW_G_MEDIA_DIR  0x1000u  /* x did not come from the selected CAS      */

/* ds rev 2 §5.3. Seven bits for the probe itself, because rev 2 is the first
 * version in which the probe can be a WRITE and therefore the first in which
 * "did the thing I claim to have timed actually happen?" has a non-trivial
 * answer. A read probe that fails is slow or cold-missing; a write probe that
 * fails can retire, report SUCCESS, and never reach memory. */
#define RW_G_PROBE_DIR      0x02000u /* executed path != declared probe_dir   */
#define RW_G_PROBE_OPCODE   0x04000u /* requested != observed, or says WrCur  */
#define RW_G_PROBE_MEDIA    0x08000u /* probe's own CAS/op is not ~1 the right way */
#define RW_G_PROBE_STATE    0x10000u /* host write probe line was not dirty   */
#define RW_G_PROBE_DATA     0x20000u /* write payload readback disagreed      */
#define RW_G_PROBE_COMPLETE 0x40000u /* fence/barrier/BSTAT completion failed  */
#define RW_G_PMON_AVAIL     0x80000u /* a counter this pass needs never opened */

/* REDUCER-ONLY, like DB_G_CHA_MATCH and DB_G_PASS_MATCH: they compare two
 * different cells (or two passes of one), so the C side always writes 0 and a
 * C-written gate_mask is never final. */
#define RW_G_QUEUE_CLASS    0x100000u /* no stable probe queue source class   */
#define RW_G_PMON_PASS_MATCH 0x200000u /* queue pass != base pass anchors     */

#define RW_G_ALL        (DB_G_ALL | RW_G_TOPOLOGY | RW_G_MEDIA_DIR | \
                         RW_G_PROBE_DIR | RW_G_PROBE_OPCODE | \
                         RW_G_PROBE_MEDIA | RW_G_PROBE_STATE | \
                         RW_G_PROBE_DATA | RW_G_PROBE_COMPLETE | \
                         RW_G_PMON_AVAIL | RW_G_QUEUE_CLASS | \
                         RW_G_PMON_PASS_MATCH)

/* The bits a C-side cell may set. RW_G_ALL minus the four reducer-only ones
 * (DB_G_CHA_MATCH, DB_G_PASS_MATCH, RW_G_QUEUE_CLASS, RW_G_PMON_PASS_MATCH). */
#define RW_G_C_SIDE     (RW_G_ALL & ~(DB_G_CHA_MATCH | DB_G_PASS_MATCH | \
                                      RW_G_QUEUE_CLASS | RW_G_PMON_PASS_MATCH))

/* The subset that decides whether a POINT may be drawn. A queue counter that
 * never opened kills the queue attribution, not the curve (ds §8). */
#define RW_G_CURVE      (RW_G_C_SIDE & ~RW_G_PMON_AVAIL)

/* Human name of ONE bit -- db_plan.h's eleven plus these two, or "?".
 * Mirrored in the reducer's GATES table. */
const char *rw_gate_name(unsigned bit);

/* '|'-joined names of every set bit, "" when @flags == 0. Returns @buf. */
const char *rw_gate_names(unsigned flags, char *buf, size_t n);

/* The first failing gate's name, for `reject_reason`; "" when @flags == 0. */
const char *rw_reject_reason(unsigned flags);

/* ---- the metrics the two new gates read -------------------------------- */

typedef struct {
    /* G_TOPOLOGY. All four are what the run ACTUALLY used, never the intent:
     * a mis-typed --press-cpus-s1 has to fail here, and it only can if these
     * come from the cpu list and the topology table. */
    rw_fig_t  fig;
    db_path_t path;
    int       pressure_socket;      /* socket every pressure cpu sits on, or
                                     * -1 when they are not all on one       */
    int       probe_cpu_in_press;   /* 1 = the probe cpu is in the pool       */

    /* G_MEDIA_DIR. Net counts on the arm's TARGET box, both directions, from
     * the one base-pass window (ds §5.1: both CAS umasks are programmed
     * together, so no second pass is needed). `pressure_dir` selects which is
     * which -- NEVER probe_dir (ds §5.4). */
    rw_dir_t pressure_dir;
    double   net_cas_sel;           /* selected direction, the x numerator,
                                     * AFTER the probe-own subtraction        */
    double   net_cas_opp;           /* the other direction, published beside  */
    double   net_cas_sel_raw;       /* BEFORE the subtraction                 */
    double   probe_own_cas_sel;     /* what was subtracted (ds §5.5)          */
    int      x_from_sel;            /* 1 = pressure_dram_gbps really used the
                                     * selected counter (a wiring assertion)  */
    int      x_probe_subtracted;    /* 1 = §5.5 was applied. A cell whose
                                     * probe owes media in the selected
                                     * direction and did NOT subtract is the
                                     * failure this flag exists to catch.     */
    int      parked;                /* a parked cell owes no media at all     */
    int      witness_pass;          /* 0 = this pass has no CAS_COUNT at all  */

    /* ---- the probe itself (ds rev 2 §5.3) ----------------------------- */
    rw_dir_t probe_dir;
    /* G_PROBE_DIR: what the code ACTUALLY ran, filled from the branch that
     * executed rather than from the cell plan, so a mis-wired dispatch fails
     * here instead of producing a mislabelled curve. */
    const char *ran_completion;     /* rw_probe_completion() of the branch    */
    /* G_PROBE_OPCODE. `observed` comes from the Phase-0 CLST capture for this
     * (probe_dir, path); NULL means "never captured", which FAILS -- an
     * unobserved opcode may not be named in a figure. */
    const char *opcode_requested;
    const char *opcode_observed;
    /* G_PROBE_MEDIA. The probe's own CAS per op on box M, measured in the SOLO
     * windows where no pressure exists. Which one is judged follows
     * PROBE_dir: a read probe owes ~1 read CAS, a write probe ~1 write CAS. */
    double   probe_cas_rd_per_op;
    double   probe_cas_wr_per_op;
    int      probe_media_blind;     /* 1 = ambient too large to judge; record */
    /* G_PROBE_STATE / _DATA / _COMPLETE. 1 = passed, and for the arms where
     * the question does not arise (a read probe has no payload) the caller
     * sets 1 -- the same idiom db_gates() uses for dev_issued on a host row. */
    int      state_ok;
    int      data_ok;
    int      complete_ok;
    /* G_PMON_AVAIL: (box, event) fds that never opened, this pass. */
    int      pmon_unavail;
} rw_meas_t;

/**
 * rw_extra_gates - RW_G_TOPOLOGY | RW_G_MEDIA_DIR for one cell.
 *
 * Does NOT call db_gates(); rw_gates() is the one that returns everything.
 * NULL @m returns both bits set. PURE.
 */
unsigned rw_extra_gates(const rw_meas_t *m);

/**
 * rw_gates - every gate of one cell: db_gates(@dm, @t) | rw_extra_gates(@m).
 *
 * DB_G_CHA_MATCH and DB_G_PASS_MATCH are never set here -- they compare two
 * different cells and belong to the reducer, exactly as in the predecessor.
 * Never read a C-written gate_mask as final. PURE.
 */
unsigned rw_gates(const db_metrics_t *dm, const rw_meas_t *m,
                  const db_thresh_t *t);

/* ---- the frozen result.csv schema (ds §7.1) ---------------------------- */

/* Identity first, db_plan.h's 89 columns VERBATIM in the middle, this
 * experiment's additions last. The middle block is produced by db_row_fmt()
 * and carries its own `schema_version` column (db_plan's block version, 3) --
 * a different number with a different meaning from `rw_schema_version`, and
 * the two must never be read as one. */
#define RW_CSV_HEADER \
    "experiment,rw_schema_version,panel,figure,probe_dir,pressure_dir,line_id," \
    "probe_requester_kind,probe_requester_socket," \
    "probe_opcode_requested,probe_opcode_observed,probe_completion," \
    "probe_seed_state," \
    "pressure_requester_kind,pressure_requester_socket,pressure_opcode," \
    DB_CSV_HEADER \
    ",x_witness,cha_witness,pressure_cha_planned,opposite_gbps," \
    "net_imc_cas_opp,press_group,press_starved,press_wraps," \
    "net_imc_cas_sel_raw,probe_own_cas_sel,probe_own_cas_opp," \
    "probe_state_ok,probe_data_ok,probe_complete_ok," \
    "dev_bstat_aw_fire,dev_bstat_w_fire,dev_bstat_b_fire,dev_barrier_bad," \
    "curve_admitted,pmon_admitted"

#define RW_CSV_NADD_HEAD 16
#define RW_CSV_NADD_TAIL 20
#define RW_CSV_NCOL      (RW_CSV_NADD_HEAD + DB_CSV_NCOL + RW_CSV_NADD_TAIL)

typedef struct {
    /* the identity block */
    rw_fig_t  fig;
    rw_dir_t  probe_dir;
    rw_dir_t  pressure_dir;
    /* probe_requester_kind / _socket come from db_path_*(); pressure_*
     * are recorded, because "the pressure is home-local" is a claim this
     * column has to be able to falsify. */
    const char *probe_opcode_observed; /* from the Phase-0 capture; "" = none */
    const char *pressure_requester_kind;   /* always "host_core" here        */
    int         pressure_requester_socket;

    /* db_plan.h's 89 columns, filled exactly as the predecessor fills them */
    db_row_t    db;

    /* the additions */
    const char *pressure_cha_planned;  /* '|'-separated, C's member order    */
    double      opposite_gbps;     /* opposite-direction verified media BW   */
    double      net_imc_cas_opp;   /* its numerator, before the /time        */
    int         press_group;       /* lines per pacing token, frozen per run */
    int         press_starved;     /* a worker ran off its slice             */
    uint64_t    press_wraps;       /* must stay 0: no-wrap is the contract   */

    /* ds rev 2 §5.5: the x numerator BEFORE the probe's own CAS was taken out,
     * and the two amounts taken out. Published beside the corrected value so
     * any reader can undo the correction rather than trust it. */
    double      net_imc_cas_sel_raw;
    double      probe_own_cas_sel;
    double      probe_own_cas_opp;

    /* The three write-probe evidence bits, as data rather than only as gate
     * bits, so a rejected cell still says WHICH evidence failed. */
    int         probe_state_ok;
    int         probe_data_ok;
    int         probe_complete_ok;

    /* Device write channel witnesses. Left at 0 on every host row and on a
     * device READ row; a reader must branch on probe_dir and the requester
     * kind, never on the value (0 here is "not applicable", not "never
     * fired"). */
    uint64_t    dev_bstat_aw_fire;
    uint64_t    dev_bstat_w_fire;
    uint64_t    dev_bstat_b_fire;
    uint64_t    dev_barrier_bad;

    /* TWO ADMISSIONS, NOT ONE. `curve_admitted` says this point may be drawn;
     * `pmon_admitted` says its queue counters may be quoted. A perfectly good
     * curve point can carry an unusable queue vector -- that is the common
     * case when a pass fails to match -- and collapsing the two would throw
     * away the point to save the counters. `db.admitted` keeps its original
     * meaning and is not touched. */
    int         curve_admitted;
    int         pmon_admitted;
} rw_row_t;

/* Zero @r, stamp the constants, and set every double to NaN so an unfilled
 * field is written EMPTY rather than as a measured zero. */
void rw_row_init(rw_row_t *r);

/* Format one CSV row (no trailing newline) into @buf. snprintf semantics:
 * returns the number of bytes that WOULD have been written. Every double is
 * %.6g, a NaN is the empty field, and the field count is exactly
 * RW_CSV_NCOL. PURE. */
int rw_row_fmt(const rw_row_t *r, char *buf, size_t n);

/* Count the commas of a formatted row + 1, so the unit test can pin the
 * header and the row to one width. PURE. */
int rw_csv_count_fields(const char *line);

#endif /* RW_PLAN_H */
