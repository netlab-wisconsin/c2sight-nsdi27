/**
 * File: src/experiments/device_flush/flush_walk_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The two WHOLE-CACHE flushes, which this project has never measured.
 *
 *   The IP exposes three flush operations on awuser[3:0] (Intel R-Tile CXL IP
 *   User Guide §2.2.2.2, PDF p18-19). Only the per-line one (0x4) has ever been
 *   run here. The other two walk a whole cache partition and carry no address:
 *
 *     FH = Flush Entire DCOH Host Cache   (awuser 0x5) — the 256 KiB / 4096-line
 *          host-memory partition (1024 sets x 4 ways). Each resident line leaves
 *          by the same D2H opcode the per-line flush would use: S ->
 *          CleanEvictNoData, E -> CleanEvict, M -> DirtyEvict.
 *     FD = Flush Entire DCOH Device Cache (awuser 0x6, Type 2 only) — the 64 KiB
 *          direct-mapped HDM$. No D2H at all: M is written to HDM media, S/E are
 *          dropped.
 *
 *   THE MEASUREMENT. For one (home, seeded device state, occupancy N) we seed N
 *   lines into the device cache and then time the bulk flush:
 *
 *       latency(N)  =  intercept  +  slope * N
 *                      ^^^^^^^^^     ^^^^^ per-line eviction cost
 *                      the empty walk (sets x ways, plus the AXI pre-drain)
 *
 *   The slope is the whole point. The single-line anchors say one CleanEvictNoData
 *   round trip costs 410 ns (device frame, doc/closed_issues/device_flush_test_plan.md
 *   §2). If the walk evicts SERIALLY the slope lands on ~410 ns/line; if it
 *   PIPELINES them the slope collapses to the issue rate and the bulk flush is
 *   cheap. Same question for M (is the DirtyEvict writeback still posted when
 *   4096 of them are in flight?) and for the HDM$ (no host trip at all).
 *
 *   THE INTERCEPT IS MEASURED, NOT MODELLED. Every rep issues the timed flush
 *   TWICE: the first walk is the measurement, the immediately-following second
 *   walk is that rep's own empty-walk floor. That is free, it is matched (same
 *   generator, same drain, same instant), and it doubles as a proof that the
 *   first walk really emptied the cache.
 *
 *   THE CROSS-PARTITION NEGATIVE CONTROL is expressible in the same schema and
 *   is the sharpest test of the p18-19 partition contract:
 *     --home hdm --op FH   HDM$ lines resident, host-cache flush issued
 *     --home s1  --op FD   host-cache lines resident, HDM$ flush issued
 *   Both must read exactly the empty walk. Anything else means the two flushes
 *   do not own disjoint partitions and every FH/FD number needs re-reading.
 *
 *   MODE 2, `--mode capacity` — THE SAME INSTRUMENT, THE OTHER TRIGGER.
 *
 *   The DCOH evicts a line for two different reasons: an EXPLICIT flush
 *   command, and a CAPACITY eviction forced by an allocation into a full set.
 *   Whether those are one engine is open ("Arm D flush != Arm B capacity path",
 *   doc/opened_issues/todolist.md). The explicit single-line flush costs 315 /
 *   325 / 328 ns net for S / E / M, and a capacity-eviction term of ~309 ns
 *   exists — but it came from a different experiment on a different instrument,
 *   so 315 vs 309 proves nothing.
 *
 *   Capacity mode measures the capacity path with THIS timer, THIS window, THIS
 *   allocation and THESE victim states, differing from the flush arm only in
 *   what TRIGGERS the eviction: fill the target cache to a chosen depth, then
 *   time ONE allocating device read of an overflow line whose set is already
 *   full. Subtract the same read against an empty cache (this run's occ = 0
 *   cell) and the remainder is the exposed capacity-eviction term.
 *
 *   The occupancy ladder is what makes that a measurement rather than an
 *   assertion: N contiguous lines put N/1024 ways in EVERY set, so the term
 *   must appear ONLY at N = capacity and must read zero below it. And
 *   `--probe-hint nc` is the negative control — RdCurr never allocates, so it
 *   can never force an eviction at any occupancy.
 *
 *   Plan: doc/closed_issues/device_flush_test_plan.md §5 P2 (this is the "new
 *   probe" that phase asks for). Results: doc/opened_issues/device_flush/.
 *
 *   Usage:
 *     sudo bin/flush_walk_probe --home s1 --op FH --states I,S,E,M \
 *          --occ-lines 0,1,64,256,1024,2048,4096 --reps 12 --out-dir log/...
 *     sudo bin/flush_walk_probe --home hdm --op FD --allow-device-hdm ...
 *     sudo bin/flush_walk_probe --home s1 --mode capacity --states I,S,E,M \
 *          --probe-hint shared --reps 12 --out-dir log/...
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   /* strcasecmp */

#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_pmon.h"
#include "coherence/corner.h"
#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "exp.h"
#include "platform/plat_mem.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"

#define LINE_SIZE     64u
#define MAX_STATES     8
#define MAX_OCC       32
#define MAX_CELLS     (MAX_STATES * MAX_OCC)

/* Seed payload for the M arm. The delta walks the pattern so a later HDM-media
 * or host read-back can tell one line's data from another's. */
#define SEED_PATTERN  0xA5A5A5A5DEADBEEFULL
#define SEED_DELTA    0x40ULL

/* DCOH cache geometry. DOCUMENTED, not measured — Intel R-Tile CXL IP User
 * Guide p14 (Type 2 DCOH) gives the PER-SLICE numbers, and this build sets
 * NUM_OF_SLICES = 2 (intel_rtile_cxl_top_cxltyp2_ed.ip, not the Table 38
 * default), so the totals are twice the page's figures:
 *   host-memory cache  2 x (512 sets x 4 ways x 64 B) = 256 KiB, 4096 lines
 *   HDM cache          2 x (512 sets x 1 way  x 64 B) =  64 KiB, 1024 lines
 * Capacity mode needs the TOTAL, because a contiguous PA walk visits both
 * slices. Do not "correct" these to the per-slice values: 128 KiB was once
 * published here and was a 4 KiB-page fragmentation artifact (retracted). */
#define CAP_HOST_LINES  4096u
#define CAP_HDM_LINES   1024u

/* Which eviction trigger the timed op uses. */
typedef enum { MODE_WALK = 0, MODE_CAPACITY = 1 } mode_e;

/* The walk-mode occupancy ladder, spelled once so capacity mode can tell "the
 * user asked for this" from "nobody passed --occ-lines". */
#define OCC_DEFAULT_WALK      "0,1,64,256,1024,2048,4096"
/* Capacity ladders are in WAYS, not in lines: 1024 contiguous lines is one way
 * in every set, so these step the host cache 1 -> 2 -> 3 -> 4 ways and the
 * direct-mapped HDM$ 0 -> conflict. The eviction term must appear only on the
 * last rung of each. */
#define OCC_DEFAULT_CAP_HOST  "0,1024,2048,3072,4096"
#define OCC_DEFAULT_CAP_HDM   "0,1,512,1024"

/* ---- options (defaults live in the variables, per plat_cli) -------------- */

static const char *g_bdf          = "0000:bd:00.1";
static const char *g_home         = "s1";
static const char *g_op           = "FH";
static const char *g_mode         = "walk";
static const char *g_probe_hint   = "shared";
static const char *g_states       = "I,S,E,M";
static const char *g_occ          = OCC_DEFAULT_WALK;
static int         g_reps         = 12;
static long long   g_window_bytes = 2 * 1024 * 1024;   /* 2 MiB allocation */
static const char *g_page         = "2m";
static int         g_hdm_node     = -1;
static int         g_imc          = 0;
static int         g_allow_hdm    = 0;

static const plat_opt_t OPTS[] = {
    { "bdf",              PLAT_OPT_STR,  &g_bdf,          "PCI BDF of the CXL device" },
    { "home",             PLAT_OPT_STR,  &g_home,         "where the SEEDED lines live: s0 | s1 | hdm" },
    { "op",               PLAT_OPT_STR,  &g_op,           "which cache the timed bulk flush walks: FH | FD (walk mode only)" },
    { "mode",             PLAT_OPT_STR,  &g_mode,         "what triggers the eviction: walk (time a bulk flush) | capacity (time one allocating read into a full set)" },
    { "probe-hint",       PLAT_OPT_STR,  &g_probe_hint,   "capacity mode: hint of the timed overflow read: shared | owned | nc. nc is the NEGATIVE CONTROL — RdCurr never allocates, so it can never evict and its net_ns must stay 0 at every occupancy. Ignored in walk mode" },
    { "states",           PLAT_OPT_STR,  &g_states,       "comma list of device start states: I,S,E,M (capacity mode: the VICTIM's state)" },
    { "occ-lines",        PLAT_OPT_STR,  &g_occ,          "comma list of resident-line counts to seed; capacity mode substitutes its own ways-based ladder when this is left at the default" },
    { "reps",             PLAT_OPT_INT,  &g_reps,         "repetitions per cell" },
    { "window-bytes",     PLAT_OPT_U64,  &g_window_bytes, "ALLOCATION size; the walked prefix is occ_lines*64, and capacity mode needs (capacity+1)*64 of it physically contiguous" },
    { "page",             PLAT_OPT_STR,  &g_page,         "page size of the window: 4k | 2m" },
    { "hdm-node",         PLAT_OPT_INT,  &g_hdm_node,     "HDM NUMA node (-1 = auto-discover)" },
    { "imc",              PLAT_OPT_FLAG, &g_imc,          "turn the iMC CAS witness on (default off)" },
    { "allow-device-hdm", PLAT_OPT_FLAG, &g_allow_hdm,    "REQUIRED before any HDM window is touched" },
    { 0 }
};

/* Root: MMIO through sysfs resourceN, /proc/self/pagemap, mlock. No MSR — the
 * CAS witness goes through perf_event_open, not /dev/cpu/N/msr. The BAR is
 * checked below against the RESOLVED --bdf rather than here, because preflight
 * reads its BDF from this struct, which is filled in before the parse. */
static const plat_pre_cfg_t PRE = { .need_root = 1, .unfreeze_pmon = 1 };

/* ---- small parsers ------------------------------------------------------- */

/* The corner axis parsers are exact-token and uppercase (corner.c is the
 * contract behind every recorded corner name); the CLI spells them lowercase.
 * Upcase into a scratch buffer rather than adding a second parser. */
static int upcase(const char *s, char *out, size_t n)
{
    size_t k = strlen(s);
    if (k + 1 > n) return -1;
    for (size_t i = 0; i <= k; i++) out[i] = (char)toupper((unsigned char)s[i]);
    return 0;
}

static int parse_home_ci(const char *s, loc_e *o)
{
    char u[16];
    return upcase(s, u, sizeof u) ? -1 : parse_home(u, o);
}

static int parse_op_ci(const char *s, op_e *o)
{
    char u[16];
    return upcase(s, u, sizeof u) ? -1 : parse_op(u, o);
}

static int parse_state_ci(const char *s, state_e *o)
{
    char u[16];
    return upcase(s, u, sizeof u) ? -1 : parse_state(u, o);
}

/* Split @s on commas into @tok[], pointing into @scratch. Returns the token
 * count, -1 on overflow. Leading blanks are skipped so "I, S" parses. */
static int split_csv(const char *s, char *scratch, size_t nscratch,
                     char **tok, int max)
{
    size_t k = strlen(s);
    if (k + 1 > nscratch) return -1;
    memcpy(scratch, s, k + 1);
    int n = 0;
    for (char *t = strtok(scratch, ","); t; t = strtok(NULL, ",")) {
        while (*t == ' ' || *t == '\t') t++;
        if (!*t) continue;
        if (n == max) return -1;
        tok[n++] = t;
    }
    return n;
}

/* strtoul with endptr checking — never atoi, which maps garbage to 0. */
static int parse_u32(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (end == s || (end && *end) || v > 0xFFFFFFFFul) return -1;
    *out = (uint32_t)v;
    return 0;
}

/* bw_alloc reports the page size it ACTUALLY got (a hugetlb request can fall
 * back), and the CSV must record what happened rather than what was asked for.
 * Name it through L0's table instead of writing a second one here. */
static const char *page_name_of(size_t hp_bytes)
{
    return plat_page_name(hp_bytes == BW_HP_1G ? PLAT_PAGE_1G :
                          hp_bytes == BW_HP_2M ? PLAT_PAGE_2M : PLAT_PAGE_4K);
}

/* ---- one measurement cell ------------------------------------------------ */

typedef struct {
    state_e  st;    /* device start state of the seeded lines */
    uint32_t occ;   /* how many lines are seeded; 0 is the floor cell — the
                     * empty walk, or capacity mode's empty-cache baseline */
} cell_t;

/* The cell's recorded name, one builder for the CSV, the console table, the
 * raw file and the dry-run plan so the four cannot drift.
 *
 * Capacity mode carries the probe hint in the name because the three hints are
 * three different measurements (an `nc` row can never evict), and its
 * start_state segment names the VICTIM's state — the probed overflow line
 * itself always starts in I. */
static void cell_name(char *buf, size_t n, mode_e mode, loc_e home, op_e op,
                      const cell_t *c, const char *hint_name)
{
    char base[64];
    case_name(base, sizeof base, home, LOC_DEV, c->st, LOC_DEV, op);
    if (mode == MODE_CAPACITY)
        snprintf(buf, n, "%s-%s@%u", base, hint_name, c->occ);
    else
        snprintf(buf, n, "%s@%u", base, c->occ);
}

/* Empty BOTH DCOH partitions. Used for the per-rep pre-clean and once on the
 * way out.
 *
 * Flushing only the partition named by --op is not enough, and the reason is
 * the cross-partition control rows. On `--home hdm --op FH` the SEEDED lines
 * live in the HDM cache while the flush walks the host cache, so a per-rep
 * pre-clean of the host partition alone never removes them: residency then
 * accumulates across reps and across cells, and the occ_lines column stops
 * describing what is actually resident. The same holds mirrored for
 * `--home s1 --op FD`. Cleaning both makes occ_lines true on every row. */
static int bulk_flush_both(tgen_handle_t *h, tgen_status_t *st)
{
    if (tgen_ext_flush_host(h, st) != 0) return -1;
    *st = TGEN_STATUS_INVALID;
    return tgen_ext_flush_dev(h, st);
}

static int bulk_flush_timed(tgen_handle_t *h, op_e op, tgen_status_t *st,
                            uint32_t *cycles)
{
    return (op == OP_FH) ? tgen_ext_flush_host_timed(h, st, cycles)
                         : tgen_ext_flush_dev_timed(h, st, cycles);
}

/* Seed @n lines starting at @pa0 into the device cache in @st.
 * ONE traffic-generator task, so the occupancy is built at the generator's own
 * rate and not by @n host MMIO round trips. */
static int seed_lines(tgen_handle_t *h, uint64_t pa0, uint32_t n, state_e state,
                      int target_hdm, tgen_status_t *out)
{
    switch (state) {
    case ST_S:  /* RdShared fill  -> device S */
        return tgen_run_read(h, pa0, n, LINE_SIZE, TGEN_HINT_RD_SHARED,
                             target_hdm, out);
    case ST_E:  /* RdOwn read fill -> device E (documented as "E or M") */
        return tgen_run_read(h, pa0, n, LINE_SIZE, TGEN_HINT_RD_OWNED,
                             target_hdm, out);
    case ST_M:  /* RdOwnNoData + write -> device M */
        return tgen_run_write(h, pa0, SEED_PATTERN, SEED_DELTA, n, LINE_SIZE,
                              TGEN_HINT_WR_OWNED, target_hdm, out);
    default:
        return -1;  /* ST_I never seeds; the caller must not reach here */
    }
}

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "flush_walk_probe",
                              "DCOH eviction cost: the bulk-flush walk vs "
                              "resident lines, or one capacity eviction",
                              OPTS, &PRE);
    if (!ctx) return 1;

#define BAIL(...) do { fprintf(stderr, __VA_ARGS__); exp_finish(ctx); return 1; } while (0)

    /* ---- resolve the plan (no hardware, no allocation yet) -------------- */

    loc_e home;
    if (parse_home_ci(g_home, &home) != 0)
        BAIL("--home must be s0 | s1 | hdm (got \"%s\")\n", g_home);

    op_e op;
    if (parse_op_ci(g_op, &op) != 0 || (op != OP_FH && op != OP_FD))
        BAIL("--op must be FH (flush entire host cache) or FD (flush entire "
             "device cache); the per-line flush F belongs to "
             "bin/cacheline_state_latency (got \"%s\")\n", g_op);

    mode_e mode;
    if      (!strcasecmp(g_mode, "walk"))     mode = MODE_WALK;
    else if (!strcasecmp(g_mode, "capacity")) mode = MODE_CAPACITY;
    else BAIL("--mode must be walk or capacity (got \"%s\")\n", g_mode);

    /* Parsed in both modes so a typo is never silently accepted, but only
     * capacity mode issues the read it describes. */
    uint8_t     probe_hint;
    const char *probe_hint_name;
    if      (!strcasecmp(g_probe_hint, "shared")) { probe_hint = TGEN_HINT_RD_SHARED; probe_hint_name = "shared"; }
    else if (!strcasecmp(g_probe_hint, "owned"))  { probe_hint = TGEN_HINT_RD_OWNED;  probe_hint_name = "owned";  }
    else if (!strcasecmp(g_probe_hint, "nc"))     { probe_hint = TGEN_HINT_RD_NC;     probe_hint_name = "nc";     }
    else BAIL("--probe-hint must be shared, owned or nc (got \"%s\")\n",
              g_probe_hint);

    /* --home picks the cache as well as the memory: a host-DRAM line can only
     * live in the host-memory partition, an HDM line only in the HDM$. */
    uint32_t    cap        = (home == LOC_DEV) ? CAP_HDM_LINES : CAP_HOST_LINES;
    const char *cap_cache  = (home == LOC_DEV) ? "HDM" : "host-memory";

    /* Capacity mode's timed op is a READ; the eviction is its side effect.
     * --op still parses (it names a bulk flush, which capacity mode never
     * issues), so the recorded op comes from the mode, not from --op. */
    op_e csv_op = (mode == MODE_CAPACITY) ? OP_R : op;

    /* Capacity mode's ladder is in ways, so it substitutes its own default.
     * Detected by value rather than by "was the flag present": a user who
     * types the walk default verbatim gets the capacity ladder, which is why
     * the resolved list is recorded separately below. */
    const char *occ_spec = g_occ;
    if (mode == MODE_CAPACITY && !strcmp(g_occ, OCC_DEFAULT_WALK))
        occ_spec = (home == LOC_DEV) ? OCC_DEFAULT_CAP_HDM
                                     : OCC_DEFAULT_CAP_HOST;

    char st_scratch[128], occ_scratch[256];
    char *st_tok[MAX_STATES], *occ_tok[MAX_OCC];

    int nstates = split_csv(g_states, st_scratch, sizeof st_scratch,
                            st_tok, MAX_STATES);
    if (nstates < 1) BAIL("--states: empty, or more than %d entries\n", MAX_STATES);

    state_e states[MAX_STATES];
    for (int i = 0; i < nstates; i++) {
        if (parse_state_ci(st_tok[i], &states[i]) != 0)
            BAIL("--states: \"%s\" is not one of I,S,E,M\n", st_tok[i]);
        if (states[i] != ST_I && states[i] != ST_S &&
            states[i] != ST_E && states[i] != ST_M)
            BAIL("--states: \"%s\" is not a device-cache start state this probe "
                 "can seed (I,S,E,M only)\n", st_tok[i]);
    }

    int nocc = split_csv(occ_spec, occ_scratch, sizeof occ_scratch,
                         occ_tok, MAX_OCC);
    if (nocc < 1) BAIL("--occ-lines: empty, or more than %d entries\n", MAX_OCC);

    uint32_t occs[MAX_OCC];
    for (int i = 0; i < nocc; i++)
        if (parse_u32(occ_tok[i], &occs[i]) != 0)
            BAIL("--occ-lines: \"%s\" is not a number\n", occ_tok[i]);

    /* Walk mode may over-seed on purpose (the extra lines are unreachable and
     * the ladder flattens, which is itself a readable result). Capacity mode
     * may not: seeding past capacity self-evicts DURING the seed, so occ would
     * stop describing residency and the ways-per-set argument would collapse. */
    if (mode == MODE_CAPACITY)
        for (int i = 0; i < nocc; i++)
            if (occs[i] > cap)
                BAIL("--occ-lines %u exceeds the %s cache's %u lines. In "
                     "capacity mode the fill must fit: seeding past capacity "
                     "self-evicts during the seed, so occ_lines would no "
                     "longer describe what is resident when the timed read "
                     "runs.\n", occs[i], cap_cache, cap);

    if (g_reps < 1)          BAIL("--reps must be >= 1\n");
    if (g_window_bytes < 64) BAIL("--window-bytes must be at least one line\n");

    plat_page_t page;
    size_t hp_bytes;
    if (!strcasecmp(g_page, "2m"))      { page = PLAT_PAGE_2M; hp_bytes = BW_HP_2M; }
    else if (!strcasecmp(g_page, "4k")) { page = PLAT_PAGE_4K; hp_bytes = BW_HP_4K; }
    else BAIL("--page must be 4k or 2m (got \"%s\")\n", g_page);

    /* Build the cell list. ST_I means "seed nothing", so it is ONE row at
     * occ_lines = 0, not one row per occupancy; and an occ_lines = 0 entry
     * under S/E/M would be that same empty walk under a state label it does
     * not actually hold, so it is dropped. */
    cell_t cells[MAX_CELLS];
    int ncells = 0, dropped_zero = 0;
    for (int si = 0; si < nstates; si++) {
        if (states[si] == ST_I) {
            cells[ncells].st = ST_I; cells[ncells].occ = 0; ncells++;
            continue;
        }
        for (int oi = 0; oi < nocc; oi++) {
            if (occs[oi] == 0) { dropped_zero++; continue; }
            cells[ncells].st = states[si]; cells[ncells].occ = occs[oi]; ncells++;
        }
    }
    if (ncells < 1) BAIL("no cells: every (state, occ_lines) pair was empty\n");

    uint32_t max_occ = 0;
    int      have_zero_cell = 0;
    for (int i = 0; i < ncells; i++) {
        if (cells[i].occ > max_occ) max_occ = cells[i].occ;
        if (cells[i].occ == 0)      have_zero_cell = 1;
    }

    /* THE OVERFLOW LINE sits at line index == the capacity, one line past the
     * deepest legal fill.
     *
     * The two slices interleave on the line address, so a contiguous PA walk
     * sees 1024 distinct sets in either cache (2 slices x 512 sets): line i
     * lands in set (i mod 1024), and N contiguous lines therefore put N/1024
     * ways in EVERY set. Line CAP wraps back to set 0, which the fill has
     * filled to N/1024 ways — so the timed read must evict at N = CAP (4 of 4
     * ways in the host cache, 1 of 1 in the direct-mapped HDM$) and must not
     * below it. Index CAP rather than 1024 is the probe because it is the
     * first colliding line that stays OUTSIDE the fill at every ladder rung.
     *
     * It has to be inside chunks[0] too, so capacity mode's contiguity
     * requirement is CAP + 1 lines regardless of the ladder's depth. */
    size_t need_lines = (mode == MODE_CAPACITY) ? (size_t)cap + 1
                                                : (size_t)max_occ;
    size_t need_bytes = need_lines * LINE_SIZE;

    char need_desc[128];
    if (mode == MODE_CAPACITY)
        snprintf(need_desc, sizeof need_desc,
                 "capacity mode's %u-line fill plus its overflow line at index "
                 "%u", cap, cap);
    else
        snprintf(need_desc, sizeof need_desc, "--occ-lines up to %u", max_occ);

    if (need_bytes > (size_t)g_window_bytes)
        BAIL("%s needs %zu B but --window-bytes is %lld. "
             "Grow the ALLOCATION; never shrink it to size a working set "
             "(that is how the DCOH host cache was mis-measured as 128 KiB).\n",
             need_desc, need_bytes, g_window_bytes);

    /* The HDM gate, checked before anything is allocated: an HDM window is the
     * one mistake in this tree that costs a power cycle. */
    if (home == LOC_DEV && !g_allow_hdm)
        BAIL("REFUSED: --home hdm touches the device's own memory and needs "
             "--allow-device-hdm.\n");

    /* Read-only sysfs walk (kernel memory-block map), no MMIO — safe to do
     * before the dry-run gate so the printed plan names the real node.
     *
     * The override may NOT stand in for discovery. The same node id picks the
     * allocation AND is the ground truth bw_buf_pa_within_node() proves against,
     * so trusting an operator-supplied number makes the proof circular:
     * `--home hdm --hdm-node 1` would allocate socket-1 host DRAM, pass its own
     * containment check, and then drive target_hdm=1 at a host-attached PA —
     * the exact MSHR wedge that only a power cycle clears. bw_run.c avoids this
     * by having no override at all; here the override is kept for diagnosis but
     * demoted to a cross-check of discovery. */
    int disc = -1;
    int have_disc = (hdm_discover(&disc) == 0 && disc >= 0);
    if (g_hdm_node >= 0 && have_disc && g_hdm_node != disc)
        BAIL("REFUSED: --hdm-node %d contradicts discovery (%d). The HDM node "
             "is what the PA-containment proof is taken against, so an override "
             "that disagrees would prove nothing.\n", g_hdm_node, disc);
    int hdm_node = have_disc ? disc : g_hdm_node;

    if (home == LOC_DEV && !have_disc)
        BAIL("REFUSED: --home hdm needs the HDM node from discovery, and "
             "discovery failed. --hdm-node alone cannot authorize it.\n");

    int node = (home == LOC_S0) ? 0 : (home == LOC_S1) ? 1 : hdm_node;
    if (node < 0)
        BAIL("cannot resolve the HDM NUMA node\n");
    int target_hdm = (home == LOC_DEV) ? 1 : 0;

    plat_report_kv_int (ctx->rep, "hdm_node_discovered", have_disc ? disc : -1);

    plat_report_kv_int (ctx->rep, "node",          node);
    plat_report_kv_int (ctx->rep, "hdm_node",      hdm_node);
    plat_report_kv_int (ctx->rep, "target_hdm",    target_hdm);
    plat_report_kv_int (ctx->rep, "cells",         ncells);
    plat_report_kv_int (ctx->rep, "max_occ_lines", (long long)max_occ);

    if (mode == MODE_CAPACITY) {
        /* occ_lines_resolved is not a duplicate of the manifest's --occ-lines:
         * capacity mode may have substituted its own ladder, and the CSV is
         * unreadable six months later without knowing which list ran. */
        plat_report_kv     (ctx->rep, "occ_lines_resolved", "%s", occ_spec);
        plat_report_kv     (ctx->rep, "target_cache",       "%s", cap_cache);
        plat_report_kv_int (ctx->rep, "cache_capacity_lines", (long long)cap);
        plat_report_kv_int (ctx->rep, "overflow_line_index",  (long long)cap);
        plat_report_kv_bool(ctx->rep, "has_baseline_cell",    have_zero_cell);
    }

    /* net_ns means "cost above the no-eviction baseline", and that baseline is
     * this run's own occ = 0 cell. Without it the column is a raw median under
     * a name that promises a difference — say so once, loudly. */
    if (mode == MODE_CAPACITY && !have_zero_cell)
        plat_report_say(ctx->rep,
            "[warn] capacity mode with no occ_lines=0 cell: this run has NO "
            "baseline, so empty_median_ns is written as 0 and net_ns is the "
            "raw median. Keep I in --states, or put 0 in --occ-lines.\n");

    /* ---- dry run: print the plan, touch nothing ------------------------- */
    if (ctx->dry_run) {
        if (mode == MODE_CAPACITY)
            plat_report_say(ctx->rep,
                "[dry-run] flush_walk_probe bdf=%s home=%s mode=capacity "
                "page=%s\n"
                "[dry-run] window=%lld B on node %d (hdm node %d), "
                "target_hdm=%d, reps=%d\n"
                "[dry-run] target cache = %s, capacity %u lines (%u B); probe "
                "hint = %s (%s)\n"
                "[dry-run] overflow line index %u at PA = pa0 + 0x%llx, where "
                "pa0 = chunks[0].phys (resolved at run time)\n"
                "[dry-run] occupancy ladder: %s\n"
                "[dry-run] would bw_alloc() the window, then REQUIRE %s == 1 "
                "before any device op\n"
                "[dry-run] would require chunks[0].bytes >= %zu B (one "
                "contiguous run covering the fill AND the overflow line, %zu "
                "lines)\n"
                "[dry-run] %d cell(s), each rep = pre-clean BOTH partitions "
                "(FH+FD), seed occ lines, ONE TIMED %s read of the overflow "
                "line; both partitions drained again at exit:\n",
                g_bdf, g_home, plat_page_name(page),
                g_window_bytes, node, hdm_node, target_hdm, g_reps,
                cap_cache, cap, cap * LINE_SIZE, probe_hint_name,
                (probe_hint == TGEN_HINT_RD_NC)
                    ? "RdCurr never allocates — the negative control, net_ns "
                      "must stay 0 at every occupancy"
                    : "allocating, so a full set must evict",
                cap, (unsigned long long)((uint64_t)cap * LINE_SIZE),
                occ_spec,
                (home == LOC_DEV) ? "bw_buf_pa_within_node(buf, hdm)"
                                  : "bw_buf_pa_outside_node(buf, hdm)",
                need_bytes, need_lines, ncells, probe_hint_name);
        else
            plat_report_say(ctx->rep,
                "[dry-run] flush_walk_probe bdf=%s home=%s op=%s page=%s\n"
                "[dry-run] window=%lld B on node %d (hdm node %d), target_hdm=%d, "
                "reps=%d\n"
                "[dry-run] would bw_alloc() the window, then REQUIRE %s == 1 "
                "before any device op\n"
                "[dry-run] would require chunks[0].bytes >= %zu B (one contiguous "
                "run covering the deepest occupancy, %u lines)\n"
                "[dry-run] %d cell(s), each rep = pre-clean BOTH partitions "
                "(FH+FD), seed, TIMED %s flush, TIMED %s flush again (the "
                "empty-walk floor); both partitions drained again at exit:\n",
                g_bdf, g_home, op_str(op), plat_page_name(page),
                g_window_bytes, node, hdm_node, target_hdm, g_reps,
                (home == LOC_DEV) ? "bw_buf_pa_within_node(buf, hdm)"
                                  : "bw_buf_pa_outside_node(buf, hdm)",
                need_bytes, max_occ, ncells,
                op_str(op), op_str(op));
        for (int i = 0; i < ncells; i++) {
            char cname[96];
            cell_name(cname, sizeof cname, mode, home, csv_op, &cells[i],
                      probe_hint_name);
            plat_report_say(ctx->rep, "[dry-run]   %s\n", cname);
        }
        if (dropped_zero)
            plat_report_say(ctx->rep,
                "[dry-run] (%d occ_lines=0 entries dropped under S/E/M — the "
                "%s is the I row)\n", dropped_zero,
                (mode == MODE_CAPACITY) ? "empty-cache baseline" : "empty walk");
        plat_report_say(ctx->rep, "[dry-run] no hardware touched.\n");
        int dfin = exp_finish(ctx);          /* -1 would exit 255; normalize */
        return dfin ? 1 : 0;
    }

    /* ---- the BAR, on the RESOLVED bdf ----------------------------------- */
    int cmd = plat_pcie_command(g_bdf);
    plat_report_kv     (ctx->rep, "bdf", "%s", g_bdf);      /* replaces in place */
    plat_report_kv_int (ctx->rep, "bar_command", cmd);
    plat_report_kv_bool(ctx->rep, "bar_armed", (cmd & 0x0006) == 0x0006);
    if ((cmd & 0x0006) != 0x0006)
        BAIL("PCIe COMMAND = 0x%04x on %s — Memory-Space and/or Bus-Master is "
             "clear, so every MMIO access is silently dropped. Run:\n"
             "  sudo setpci -s %s COMMAND=0x006\n", cmd, g_bdf, g_bdf);

    /* ---- state that the cleanup path must see --------------------------- */
    tgen_handle_t h;
    int       tgen_opened = 0;
    bw_buf_t *buf         = NULL;
    bw_imc_t *imc0 = NULL, *imc1 = NULL;
    uint64_t *flush_ns = NULL, *empty_ns = NULL;
    int rc = 0;

    if (tgen_open(&h, g_bdf) != 0) {
        fprintf(stderr, "tgen_open(%s) failed\n", g_bdf);
        exp_finish(ctx);
        return 1;
    }
    tgen_opened = 1;

    /* Identity + health, both read-only: which bitstream is loaded, and is the
     * FSM idle. A busy or wedged generator must not be driven (run trap #11b). */
    uint64_t rtl_ts = 0;
    if (avmm_mem_read64(&h.mem, TIMESTAMP_OFFSET, &rtl_ts) == 0)
        plat_report_kv(ctx->rep, "rtl_timestamp", "0x%016llx",
                       (unsigned long long)rtl_ts);
    if (tgen_check_ready(&h) != 0) {
        fprintf(stderr, "REFUSED: the traffic generator is not idle. Check for "
                        "another TGEN user (scripts/dev_ready.py, ps).\n");
        rc = 1;
        goto out;
    }
    /* TGEN_MODE is sticky across processes; pin it so a leftover SERIALIZE from
     * someone else's run cannot change how the occupancy is built. */
    if (tgen_set_mode(&h, 0) != 0) {
        fprintf(stderr, "tgen_set_mode(0) failed\n");
        rc = 1;
        goto out;
    }

    /* ---- the window ----------------------------------------------------- */
    buf = bw_alloc((size_t)g_window_bytes, node, hp_bytes);
    if (!buf) {
        fprintf(stderr, "bw_alloc(%lld B, node %d) failed\n", g_window_bytes, node);
        rc = 1;
        goto out;
    }
    bw_buf_describe(buf, "flush_walk");

    /* THE target_hdm PROOF. The hint bit is derived from where the buffer
     * demonstrably IS, never from a flag, and BOTH directions are checked:
     * either mistake wedges the DCOH MSHR until a power cycle (run trap #3).
     * "Cannot read the node's PA window" (-1) is a refusal, not a free pass. */
    {
        int verdict = (home == LOC_DEV) ? bw_buf_pa_within_node(buf, hdm_node)
                                        : bw_buf_pa_outside_node(buf, hdm_node);
        plat_report_kv(ctx->rep, "pa_proof", "%s",
                       (home == LOC_DEV) ? "within_hdm_node" : "outside_hdm_node");
        plat_report_kv_bool(ctx->rep, "pa_proof_ok", verdict == 1);
        if (verdict != 1) {
            fprintf(stderr,
                "REFUSED: cannot prove the window is %s the HDM window of node "
                "%d (%s).\n  target_hdm=%d would be a guess, and a wrong guess "
                "wedges the DCOH MSHR until a power cycle.\n",
                (home == LOC_DEV) ? "inside" : "outside", hdm_node,
                verdict < 0 ? "node PA window unreadable" : "chunk outside/mixed",
                target_hdm);
            rc = 1;
            goto out;
        }
    }

    /* ONE physically contiguous run must cover the deepest occupancy: the walk
     * assumes a contiguous PA prefix maps to distinct cache sets, and a split
     * window silently breaks that argument. */
    plat_report_kv_int (ctx->rep, "nchunks",      buf->nchunks);
    plat_report_kv     (ctx->rep, "chunk0_phys",  "0x%llx",
                        (unsigned long long)buf->chunks[0].phys);
    plat_report_kv_int (ctx->rep, "chunk0_bytes", (long long)buf->chunks[0].bytes);
    plat_report_kv     (ctx->rep, "page_actual",  "%s", page_name_of(buf->hp_bytes));
    if (buf->chunks[0].bytes < need_bytes) {
        fprintf(stderr,
            "REFUSED: chunks[0] is %zu B but %s needs %zu B "
            "contiguous (%zu lines).\n  Reserve 2 MiB hugepages on node %d and "
            "re-run.\n", buf->chunks[0].bytes,
            (mode == MODE_CAPACITY) ? "the fill plus the overflow line"
                                    : "the deepest occupancy",
            need_bytes, need_lines, node);
        rc = 1;
        goto out;
    }
    uint64_t pa0 = buf->chunks[0].phys;
    const char *page_actual = page_name_of(buf->hp_bytes);

    /* Fixed for the whole run: the fill starts at pa0 and the probe reads the
     * line CAP past it, which shares a set with pa0 (see the derivation above). */
    uint64_t overflow_pa = pa0 + (uint64_t)cap * LINE_SIZE;
    if (mode == MODE_CAPACITY)
        plat_report_kv(ctx->rep, "overflow_pa", "0x%llx",
                       (unsigned long long)overflow_pa);

    /* ---- the iMC CAS witness (optional) --------------------------------- */
    if (g_imc) {
        imc0 = bw_imc_open(0);
        imc1 = bw_imc_open(1);
        if (!imc0) fprintf(stderr, "[warn] bw_imc_open(0) failed — CAS s0 stays 0\n");
        if (!imc1) fprintf(stderr, "[warn] bw_imc_open(1) failed — CAS s1 stays 0\n");
    }
    plat_report_kv_bool(ctx->rep, "imc_s0", imc0 != NULL);
    plat_report_kv_bool(ctx->rep, "imc_s1", imc1 != NULL);

    flush_ns = malloc((size_t)g_reps * sizeof *flush_ns);
    empty_ns = malloc((size_t)g_reps * sizeof *empty_ns);
    if (!flush_ns || !empty_ns) {
        fprintf(stderr, "alloc failed\n");
        rc = 1;
        goto out;
    }

    /* ---- output contracts ----------------------------------------------- */
    plat_report_csv_header(ctx->rep,
        "case,home,start_state,op,occ_lines,occ_bytes,page,reps,samples,"
        "median_ns,p25_ns,p75_ns,min_ns,max_ns,empty_median_ns,net_ns,"
        "ns_per_line,cas_rd_s0,cas_wr_s0,cas_rd_s1,cas_wr_s1,rc");

    FILE *raw = plat_report_raw(ctx->rep, "samples.csv");
    if (raw)
        fprintf(raw, "case,home,start_state,op,occ_lines,rep,phase,cycles,"
                     "latency_ns\n");

    plat_report_say(ctx->rep,
        "flush_walk_probe home=%s op=%s node=%d target_hdm=%d page=%s "
        "window=%lld B pa0=0x%llx reps=%d\n",
        home_str(home), op_str(op), node, target_hdm, page_actual,
        g_window_bytes, (unsigned long long)pa0, g_reps);
    if (mode == MODE_CAPACITY)
        plat_report_say(ctx->rep,
            "  mode=capacity cache=%s capacity=%u lines probe_hint=%s "
            "overflow_line=%u pa=0x%llx\n",
            cap_cache, cap, probe_hint_name, cap,
            (unsigned long long)overflow_pa);
    plat_report_say(ctx->rep,
        "  %-26s %6s %10s %10s %10s %9s\n",
        "case", "lines", "median_ns", "empty_ns", "net_ns", "ns/line");

    /* ---- the sweep ------------------------------------------------------- */
    /* Capacity mode's baseline is this run's own occ = 0 cell, latched when it
     * completes and reused by every later cell — the ladder is enumerated with
     * it first. Walk mode ignores these: it measures its floor per rep. */
    double empty_med  = 0.0;
    int    have_empty = 0;

    for (int ci = 0; ci < ncells && rc == 0; ci++) {
        cell_t   c = cells[ci];
        char cname[96];
        cell_name(cname, sizeof cname, mode, home, csv_op, &c, probe_hint_name);

        int      n = 0;          /* samples actually collected */
        int      cell_rc = 0;
        double   cas[4] = { 0, 0, 0, 0 };   /* rd_s0, wr_s0, rd_s1, wr_s1 */

        for (int rep = 0; rep < g_reps; rep++) {
            tgen_status_t st;
            uint32_t cyc = 0;

            /* 1. PRE-CLEAN — start every rep from a known-empty DCOH. Both
             * partitions, so occ_lines is the true residency on the
             * cross-partition rows too (see bulk_flush_both). */
            st = TGEN_STATUS_INVALID;
            if (bulk_flush_both(&h, &st) != 0) {
                fprintf(stderr, "[%s rep %d] pre-clean flush failed "
                        "(status=%s)\n", cname, rep, tgen_status_str(st));
                cell_rc = 2;
                break;
            }

            /* 2. SEED — one task over the first occ lines. Skipped for I. */
            if (c.occ) {
                st = TGEN_STATUS_INVALID;
                if (seed_lines(&h, pa0, c.occ, c.st, target_hdm, &st) != 0) {
                    fprintf(stderr, "[%s rep %d] seeding %u lines in %s failed "
                            "(status=%s)\n", cname, rep, c.occ,
                            state_tag(c.st), tgen_status_str(st));
                    cell_rc = 3;
                    break;
                }
            }

            /* 3. MEASURE — the timed op, bracketed by the CAS read.
             *    walk:     the whole-cache flush.
             *    capacity: ONE allocating read of the overflow line, into the
             *              set the seed has just filled. Everything around this
             *              call is identical in the two modes, so the only
             *              difference between the two numbers is what TRIGGERS
             *              the eviction — which is the whole point. */
            bw_imc_res_t a0 = { 0 }, a1 = { 0 }, b0 = { 0 }, b1 = { 0 };
            int have0 = (imc0 && bw_imc_read(imc0, &a0) == 0);
            int have1 = (imc1 && bw_imc_read(imc1, &a1) == 0);

            st = TGEN_STATUS_INVALID;
            int meas_rc = (mode == MODE_CAPACITY)
                        ? tgen_run_read_timed(&h, overflow_pa, probe_hint,
                                              target_hdm, &st, &cyc)
                        : bulk_flush_timed(&h, op, &st, &cyc);
            if (meas_rc != 0) {
                if (mode == MODE_CAPACITY)
                    fprintf(stderr, "[%s rep %d] TIMED %s read of the overflow "
                            "line (PA 0x%llx) failed (status=%s)\n", cname, rep,
                            probe_hint_name, (unsigned long long)overflow_pa,
                            tgen_status_str(st));
                else
                    fprintf(stderr, "[%s rep %d] TIMED %s flush failed (status=%s)\n",
                            cname, rep, op_str(op), tgen_status_str(st));
                cell_rc = 4;
                break;
            }
            if (have0 && bw_imc_read(imc0, &b0) == 0) {
                cas[0] += (double)(b0.cas_read  - a0.cas_read);
                cas[1] += (double)(b0.cas_write - a0.cas_write);
            }
            if (have1 && bw_imc_read(imc1, &b1) == 0) {
                cas[2] += (double)(b1.cas_read  - a1.cas_read);
                cas[3] += (double)(b1.cas_write - a1.cas_write);
            }
            flush_ns[n] = tgen_cycles_to_ns(cyc);
            if (raw)
                fprintf(raw, "%s,%s,%s,%s,%u,%d,%s,%u,%llu\n", cname,
                        home_str(home), state_tag(c.st), op_str(csv_op), c.occ,
                        rep, (mode == MODE_CAPACITY) ? "probe" : "flush",
                        cyc, (unsigned long long)flush_ns[n]);

            /* 4. FLOOR — the same walk again, immediately. Free control: it is
             *    this rep's own empty-walk intercept AND the proof that step 3
             *    actually emptied the partition.
             *
             *    Capacity mode has no analogue: repeating the probe read would
             *    hit the line just allocated, not re-measure the eviction. Its
             *    baseline is a whole CELL (occ = 0), not a second op. */
            if (mode == MODE_WALK) {
                st = TGEN_STATUS_INVALID;
                cyc = 0;
                if (bulk_flush_timed(&h, op, &st, &cyc) != 0) {
                    fprintf(stderr, "[%s rep %d] empty-walk %s flush failed "
                            "(status=%s)\n", cname, rep, op_str(op),
                            tgen_status_str(st));
                    cell_rc = 5;
                    break;
                }
                empty_ns[n] = tgen_cycles_to_ns(cyc);
                if (raw)
                    fprintf(raw, "%s,%s,%s,%s,%u,%d,empty,%u,%llu\n", cname,
                            home_str(home), state_tag(c.st), op_str(op), c.occ,
                            rep, cyc, (unsigned long long)empty_ns[n]);
            }
            n++;
        }

        plat_dist_t df, de;
        memset(&df, 0, sizeof df);
        memset(&de, 0, sizeof de);
        if (n > 0) {
            plat_dist_u64(flush_ns, (size_t)n, &df);
            if (mode == MODE_WALK) plat_dist_u64(empty_ns, (size_t)n, &de);
        }

        /* Latch the capacity baseline BEFORE using it, so the occ = 0 cell
         * subtracts from itself and reports net 0 rather than its own median. */
        if (mode == MODE_CAPACITY && c.occ == 0 && n > 0 && !have_empty) {
            empty_med  = df.p50;
            have_empty = 1;
        }
        double base = (mode == MODE_CAPACITY) ? (have_empty ? empty_med : 0.0)
                                              : de.p50;
        double net  = df.p50 - base;
        /* Per TIMED FLUSH, matching the contract's "per op" — the op here is
         * one whole-cache walk. Dividing by occ_lines as well would give the I
         * row (occ 0) a different unit from every other row, and the two would
         * then look directly comparable in the CSV when they are not. Divide by
         * occ_lines yourself if you want a per-line figure. */
        double denom = (double)(n > 0 ? n : 1);

        char nspl[32];
        /* Capacity mode times ONE op, not occ_lines of them, so a per-line
         * figure would be arithmetic with no referent. Leave the column empty. */
        if (mode == MODE_CAPACITY) nspl[0] = '\0';
        else if (c.occ) snprintf(nspl, sizeof nspl, "%.2f", net / (double)c.occ);
        else            nspl[0] = '\0';

        plat_report_csv_row(ctx->rep,
            "%s,%s,%s,%s,%u,%llu,%s,%d,%d,"
            "%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%s,"
            "%.4f,%.4f,%.4f,%.4f,%d",
            cname, home_str(home), state_tag(c.st), op_str(csv_op),
            c.occ, (unsigned long long)c.occ * LINE_SIZE, page_actual,
            g_reps, n,
            df.p50, df.p25, df.p75, df.min, df.max, base, net, nspl,
            cas[0] / denom, cas[1] / denom, cas[2] / denom, cas[3] / denom,
            cell_rc);

        plat_report_say(ctx->rep, "  %-26s %6u %10.1f %10.1f %10.1f %9s%s\n",
                        cname, c.occ, df.p50, base, net,
                        nspl[0] ? nspl : "-",
                        cell_rc ? "   <- FAILED" : "");

        if (cell_rc) {
            /* Stop the whole sweep: a generator that just failed a task may be
             * wedged, and driving it further is how a session loses a night. */
            fprintf(stderr, "aborting the sweep after %s (rc=%d). Check the FSM "
                    "with scripts/dev_ready.py before re-running.\n",
                    cname, cell_rc);
            rc = 1;
        }
    }

out:
    /* Leave the DCOH empty, ALWAYS, before the pages go back to the kernel.
     *
     * This is not politeness. A cell's last operation flushes one partition, so
     * on a cross-partition row the process would otherwise exit with up to 4096
     * host-DRAM lines still held in the device cache in M — while bw_free()
     * hands those very hugepages back for anyone to reuse. It also leaves that
     * many stale device entries in the socket-1 CHA snoop filter, which is
     * exactly the structure the Goal-3 host-interference experiments measure.
     * The next tool on this box would inherit a corrupted starting state with
     * nothing to tell it so.
     *
     * Skipped only when a task already failed: the generator may be wedged, and
     * FLUSH_HOST is the heaviest op to hand a wedged IP. */
    if (tgen_opened && rc == 0) {
        tgen_status_t st = TGEN_STATUS_INVALID;
        if (bulk_flush_both(&h, &st) != 0)
            fprintf(stderr, "[warn] exit DCOH drain failed (status=%s) — the "
                    "device may still hold lines from this run; flush it before "
                    "trusting the next measurement.\n", tgen_status_str(st));
    }
    if (imc0) bw_imc_close(imc0);
    if (imc1) bw_imc_close(imc1);
    free(flush_ns);
    free(empty_ns);
    if (buf) bw_free(buf);
    if (tgen_opened) tgen_close(&h);
    int fin = exp_finish(ctx);
    return rc ? rc : (fin ? 1 : 0);
#undef BAIL
}
