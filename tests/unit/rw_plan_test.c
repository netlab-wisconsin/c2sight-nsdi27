/**
 * File: tests/unit/rw_plan_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md
 *                §3.1, §4, §5.2, §5.4, §7.1, §11.
 *   Execution plan: doc/specs/2026-08-31-dram-bwlat-path2-path4-plan.zh.md
 *                Task 1, Task 4.
 *
 *   The PURE half of dram_rw_bwlat, driven with no root, no PMU and no FPGA:
 *   the two added axes, the figure grouping, the four lines per figure, the
 *   two added gates with the failure fixtures ds §5.4 names, and the frozen
 *   107-column schema.
 *
 *   THIS TEST ALSO GUARDS AGAINST THE WITHDRAWN DESIGN COMING BACK (ds §11).
 *   The 2026-08-31 campaign had five lines per figure, HDM rows, device
 *   pressure and a `mixed` arm. Every one of those is asserted ABSENT here,
 *   because the way a retracted design returns is not as a decision -- it is
 *   as a string somebody re-adds to a table.
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/dram_rw_bwlat/rw_plan.h"

static int fails;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fails++;                                                         \
            printf("  FAIL %s:%d  ", __func__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

/* ---- the two added axes ------------------------------------------------- */

static void test_dir_axes(void)
{
    rw_dir_t d;
    CHECK(rw_dir_parse("read", &d) == 0 && d == RW_DIR_READ, "read parses");
    CHECK(rw_dir_parse("write", &d) == 0 && d == RW_DIR_WRITE, "write parses");
    CHECK(rw_dir_parse("WRITE", &d) == 0 && d == RW_DIR_WRITE, "parse is case-insensitive");
    CHECK(rw_dir_parse("rw", &d) != 0, "\"rw\" is not a direction");
    CHECK(rw_dir_parse("mixed", &d) != 0, "the withdrawn design's `mixed` must not parse");
    CHECK(rw_dir_parse(NULL, &d) != 0, "NULL is refused");
    CHECK(!strcmp(rw_dir_name(RW_DIR_READ), "read"), "read name");
    CHECK(!strcmp(rw_dir_name(RW_DIR_WRITE), "write"), "write name");
    CHECK(!strcmp(rw_dir_name((rw_dir_t)7), "?"), "a bad enum names itself ?");

    /* ds §2.1: the pressure opcodes are frozen, and the PRESSURE is never the
     * device -- this experiment has no device pressure at all. */
    CHECK(!strcmp(rw_press_opcode(RW_DIR_READ), "scatter_read"), "read pressure opcode");
    CHECK(!strcmp(rw_press_opcode(RW_DIR_WRITE), "nt_store"), "write pressure opcode");
    for (int i = 0; i < RW_DIR_N; i++) {
        const char *o = rw_press_opcode((rw_dir_t)i);
        CHECK(strcmp(o, "WOWrInvF") != 0, "%s is a device opcode", o);
        CHECK(strcmp(o, "WrCur") != 0, "WrCur does not exist on this IP");
        CHECK(strcmp(o, "RdCurr") != 0, "%s: the pressure is never the device", o);
    }

    /* ---- the four PROBE opcodes (ds rev 2 §2.1, §2.2) -------------------- */
    CHECK(!strcmp(rw_probe_opcode(RW_DIR_READ,  DB_PATH_INTRAC), "load"),
          "the host read probe is a plain load");
    CHECK(!strcmp(rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTRAC), "clflush_writeback"),
          "the host write probe is a CLFLUSH-triggered writeback, not a store");
    CHECK(!strcmp(rw_probe_opcode(RW_DIR_READ,  DB_PATH_INTERD), "RdCurr"),
          "the device read probe is RdCurr");
    /* THE DEVICE WRITE PROBE IS `WOWrInvF`, AND IT CAN NEVER BE `WrCur`.
     * `WrCur` is a CXL 3.0 opcode; this R-Tile IP is CXL 1.1/2.0 and exposes
     * no hint that reaches it (doc/fpga_spec.md §4.7 lists it under "not
     * reachable"). The experiment owner approved the WOWrInvF fallback on
     * 2026-09-01 on the condition that every artifact says WOWrInvF. */
    CHECK(!strcmp(rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTERD), "WOWrInvF"),
          "the device write probe is WOWrInvF");
    CHECK(!strcmp(rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTERCD), "WOWrInvF"),
          "InterCD writes with the same opcode as InterD");

    /* NO probe string, in any combination, may name WrCur. */
    for (int d = 0; d < RW_DIR_N; d++)
        for (int i = 0; i < DB_PATH_N; i++) {
            CHECK(strstr(rw_probe_opcode((rw_dir_t)d, (db_path_t)i), "WrCur") == NULL,
                  "rw_probe_opcode(%d,%d) named WrCur", d, i);
            CHECK(strstr(rw_probe_completion((rw_dir_t)d, (db_path_t)i), "WrCur") == NULL,
                  "rw_probe_completion(%d,%d) named WrCur", d, i);
            CHECK(strstr(rw_probe_seed_state((rw_dir_t)d, (db_path_t)i), "WrCur") == NULL,
                  "rw_probe_seed_state(%d,%d) named WrCur", d, i);
        }

    /* ---- completion boundaries ------------------------------------------ */
    CHECK(!strcmp(rw_probe_completion(RW_DIR_READ,  DB_PATH_INTRAC), "dependent_load"), "host read");
    CHECK(!strcmp(rw_probe_completion(RW_DIR_WRITE, DB_PATH_INTRAC), "clflush_mfence"), "host write");
    CHECK(!strcmp(rw_probe_completion(RW_DIR_READ,  DB_PATH_INTERD), "rdcurr_data"), "dev read");
    /* NOT the B response: B fires when the DCOH commits, and the line may
     * still be draining. The barrier is inside the timed interval. */
    CHECK(!strcmp(rw_probe_completion(RW_DIR_WRITE, DB_PATH_INTERD), "wowrinvf_barrier"),
          "the device write boundary must include the Write-Barrier");

    /* ---- seed state: exactly one probe needs construction ---------------- */
    CHECK(!strcmp(rw_probe_seed_state(RW_DIR_WRITE, DB_PATH_INTRAC), "dirty_private"),
          "the host write probe needs a dirty line");
    CHECK(!strcmp(rw_probe_seed_state(RW_DIR_READ,  DB_PATH_INTRAC), "cold"), "host read is cold");
    CHECK(!strcmp(rw_probe_seed_state(RW_DIR_READ,  DB_PATH_INTERD), "cold"), "dev read is cold");
    CHECK(!strcmp(rw_probe_seed_state(RW_DIR_WRITE, DB_PATH_INTERD), "cold"), "dev write is cold");

    CHECK(rw_probe_is_write(RW_DIR_WRITE) && !rw_probe_is_write(RW_DIR_READ),
          "rw_probe_is_write");

    /* ---- the pass vocabulary -------------------------------------------- */
    CHECK(!strcmp(rw_pass_name(GD_PASS_BASE), "base"), "base");
    CHECK(!strcmp(rw_pass_name(GD_PASS_QUEUE), "queue_read"),
          "this experiment's read-side pass must say WHICH queue");
    CHECK(!strcmp(rw_pass_name(GD_PASS_QUEUE_WR), "queue_write"), "queue_write");
    CHECK(!strcmp(rw_pass_name(GD_PASS_DEEP), "deep"), "deep");
    CHECK(!strcmp(rw_pass_name((gd_pass_t)99), "?"), "a bad pass names itself ?");
    /* That gd_pass_parse() accepts BOTH spellings is checked by the probe's
     * own --selftest: this file links no PMU code, deliberately. */

    /* The x witness names the counter, and there is no soft-x here (ds §2). */
    CHECK(!strcmp(rw_x_witness(RW_DIR_READ), "imc_cas_rd"), "read x witness");
    CHECK(!strcmp(rw_x_witness(RW_DIR_WRITE), "imc_cas_wr"), "write x witness");
    for (int i = 0; i < RW_DIR_N; i++)
        CHECK(strcmp(rw_x_witness((rw_dir_t)i), "soft_ops") != 0,
              "soft x belongs to the withdrawn design");

    /* The CHA witness is per direction, and the reason is measured, not a
     * preference: the read arm owes ~1.00 directory lookups per pressure op
     * and the write arm ~0.001-0.066, so only the read arm's per-CHA census
     * is a census of its own traffic. */
    CHECK(!strcmp(rw_cha_witness(RW_DIR_READ), "measured"), "read CHA witness");
    CHECK(!strcmp(rw_cha_witness(RW_DIR_WRITE), "planned"), "write CHA witness");
    CHECK(!strcmp(rw_cha_witness((rw_dir_t)7), "?"), "a bad enum names itself ?");
}

static void test_figures(void)
{
    rw_fig_t f;
    CHECK(rw_fig_parse("path2", &f) == 0 && f == RW_FIG_PATH2, "path2 parses");
    CHECK(rw_fig_parse("PATH4", &f) == 0 && f == RW_FIG_PATH4, "path4 parses");
    CHECK(rw_fig_parse("path1", &f) != 0, "there is no path1 figure here");
    CHECK(rw_fig_parse("path3", &f) != 0, "there is no path3");
    CHECK(!strcmp(rw_fig_name(RW_FIG_PATH2), "path2"), "path2 name");
    CHECK(!strcmp(rw_fig_name((rw_fig_t)9), "?"), "a bad enum names itself ?");

    /* ds §3.1: the figure IS the home socket. */
    CHECK(rw_fig_home_socket(RW_FIG_PATH2) == 1, "path2 homes on S1");
    CHECK(rw_fig_home_socket(RW_FIG_PATH4) == 0, "path4 homes on S0");
    CHECK(rw_fig_home_socket((rw_fig_t)9) == -1, "a bad enum has no socket");
}

/* ---- exactly four lines per figure -------------------------------------- */

static void test_four_lines_per_figure(void)
{
    CHECK(RW_PATHS_PER_FIG == 2, "a figure holds two probe paths");
    CHECK(RW_LINES_PER_FIG == 4, "a figure draws exactly FOUR lines, not five");

    db_path_t p2[RW_PATHS_PER_FIG], p4[RW_PATHS_PER_FIG];
    CHECK(rw_fig_paths(RW_FIG_PATH2, p2, RW_PATHS_PER_FIG) == RW_PATHS_PER_FIG,
          "path2 path count");
    CHECK(rw_fig_paths(RW_FIG_PATH4, p4, RW_PATHS_PER_FIG) == RW_PATHS_PER_FIG,
          "path4 path count");
    const db_path_t want2[RW_PATHS_PER_FIG] = { DB_PATH_INTRAC, DB_PATH_INTERD };
    const db_path_t want4[RW_PATHS_PER_FIG] = { DB_PATH_INTERC, DB_PATH_INTERCD };
    for (int i = 0; i < RW_PATHS_PER_FIG; i++) {
        CHECK(p2[i] == want2[i], "path2 path %d is %s, want %s", i,
              db_path_name(p2[i]), db_path_name(want2[i]));
        CHECK(p4[i] == want4[i], "path4 path %d is %s, want %s", i,
              db_path_name(p4[i]), db_path_name(want4[i]));
    }
    /* Host line first, device line second, in both figures. */
    CHECK(!db_path_is_device(p2[0]) && db_path_is_device(p2[1]),
          "path2 legend order is host then device");
    CHECK(!db_path_is_device(p4[0]) && db_path_is_device(p4[1]),
          "path4 legend order is host then device");

    CHECK(rw_fig_paths(RW_FIG_PATH2, p2, 1) == -1, "a short buffer is refused");
    CHECK(rw_fig_paths((rw_fig_t)9, p2, RW_PATHS_PER_FIG) == -1, "a bad enum is refused");

    /* Every path sits in exactly one figure, and the figure it sits in is the
     * one db_path_home_socket() already implies -- the two must be one table. */
    for (int i = 0; i < DB_PATH_N; i++) {
        const db_path_t q = (db_path_t)i;
        int n = 0;
        for (int g = 0; g < RW_FIG_N; g++) if (rw_path_in_fig((rw_fig_t)g, q)) n++;
        CHECK(n == 1, "%s appears in %d figures, want 1", db_path_name(q), n);
        CHECK(rw_fig_home_socket(rw_fig_of_path(q)) == db_path_home_socket(q),
              "%s: figure and home socket disagree", db_path_name(q));
    }
    CHECK(!rw_path_in_fig(RW_FIG_PATH4, DB_PATH_INTRAC), "IntraC leaked into path4");
    CHECK(!rw_path_in_fig(RW_FIG_PATH2, DB_PATH_INTERCD), "InterCD leaked into path2");
    CHECK(!rw_path_in_fig((rw_fig_t)9, DB_PATH_INTRAC), "a bad figure holds nothing");

    /* ds §3.1: Path4 moves the MEMORY side, never the requester. */
    for (int i = 0; i < DB_PATH_N; i++)
        CHECK(db_path_requester_socket((db_path_t)i) == 1,
              "%s moved its requester off S1", db_path_name((db_path_t)i));

    /* And the pressure socket of a figure is its home socket, for both of its
     * paths -- that is the whole claim RW_G_TOPOLOGY defends. */
    CHECK(db_path_home_socket(DB_PATH_INTRAC) == 1 &&
          db_path_home_socket(DB_PATH_INTERD) == 1, "path2 pressure is S1");
    CHECK(db_path_home_socket(DB_PATH_INTERC) == 0 &&
          db_path_home_socket(DB_PATH_INTERCD) == 0, "path4 pressure is S0");
}

static void test_identities(void)
{
    char b[64];
    /* The eight legend strings, spelled out. Nothing else may appear on a
     * figure (ds §3.1), and the extractor and the caption read these. */
    const char *want[RW_FIG_N][RW_LINES_PER_FIG] = {
        { "IntraC-same", "IntraC-diff", "InterD-same", "InterD-diff" },
        { "InterC-same", "InterC-diff", "InterCD-same", "InterCD-diff" },
    };
    for (int g = 0; g < RW_FIG_N; g++) {
        db_path_t pp[RW_PATHS_PER_FIG];
        rw_fig_paths((rw_fig_t)g, pp, RW_PATHS_PER_FIG);
        int k = 0;
        for (int i = 0; i < RW_PATHS_PER_FIG; i++)
            for (int r = 0; r < DB_IMC_REL_N; r++) {
                rw_line_id(pp[i], (db_imc_rel_t)r, b, sizeof b);
                CHECK(!strcmp(b, want[g][k]), "%s line %d is %s, want %s",
                      rw_fig_name((rw_fig_t)g), k, b, want[g][k]);
                k++;
            }
        CHECK(k == RW_LINES_PER_FIG, "%s drew %d lines", rw_fig_name((rw_fig_t)g), k);
    }

    char c[192];
    rw_cell_id(RW_FIG_PATH4, RW_DIR_WRITE, RW_DIR_READ, DB_PATH_INTERCD,
               DB_IMC_DIFF, "0.70", 2, c, sizeof c);
    CHECK(!strcmp(c, "path4.probe_write.pressure_read.InterCD.diff.0.70.r2"),
          "cell id is %s", c);
    rw_cell_id(RW_FIG_PATH2, RW_DIR_READ, RW_DIR_READ, DB_PATH_INTRAC,
               DB_IMC_SAME, "parked", 0, c, sizeof c);
    CHECK(!strcmp(c, "path2.probe_read.pressure_read.IntraC.same.parked.r0"),
          "cell id is %s", c);

    /* THE TWO DIRECTIONS MUST NOT COLLAPSE. Swapping them has to give a
     * different id: without that, (write probe, read pressure) and (read
     * probe, write pressure) would be ONE logical cell, and the reducer's
     * cross-pass join would silently compare two different measurements. */
    {
        char a[192], b2[192];
        rw_cell_id(RW_FIG_PATH2, RW_DIR_WRITE, RW_DIR_READ, DB_PATH_INTRAC,
                   DB_IMC_SAME, "0.50", 1, a, sizeof a);
        rw_cell_id(RW_FIG_PATH2, RW_DIR_READ, RW_DIR_WRITE, DB_PATH_INTRAC,
                   DB_IMC_SAME, "0.50", 1, b2, sizeof b2);
        CHECK(strcmp(a, b2) != 0, "swapping the two directions gave one cell id");
        CHECK(strstr(a, "probe_write") && strstr(a, "pressure_read"),
              "each axis is labelled in the id: %s", a);
    }

    /* ---- exactly eight panels, all distinct ----------------------------- */
    {
        char seen[RW_PANEL_N][96];
        int k = 0;
        for (int g = 0; g < RW_FIG_N; g++)
            for (int pd = 0; pd < RW_DIR_N; pd++)
                for (int sd = 0; sd < RW_DIR_N; sd++)
                    rw_panel_id((rw_fig_t)g, (rw_dir_t)pd, (rw_dir_t)sd,
                                seen[k++], sizeof seen[0]);
        CHECK(RW_PANEL_N == 8, "RW_PANEL_N is %d, not 8", RW_PANEL_N);
        CHECK(k == 8, "built %d panels", k);
        for (int i = 0; i < k; i++)
            for (int j = i + 1; j < k; j++)
                CHECK(strcmp(seen[i], seen[j]) != 0,
                      "panels %s and %s share a name", seen[i], seen[j]);
        char pn[96];
        CHECK(!strcmp(rw_panel_id(RW_FIG_PATH2, RW_DIR_WRITE, RW_DIR_READ,
                                  pn, sizeof pn),
                      "path2_probe_write_pressure_read"), "panel id is %s", pn);
        /* The panel name spells which axis is which; `path2_write_read` would
         * be a coin flip for the reader. */
        CHECK(strstr(pn, "probe_") && strstr(pn, "pressure_"),
              "the panel id must label both axes");
    }
}

/* ---- the order over all four axes --------------------------------------- */

static void test_order(void)
{
    enum { NPD = 2, NSD = 2, NP = 2, NR = 2, NT = 7,
           N = NPD * NSD * NP * NR * NT };
    int o[N], o2[N], seen[N];

    CHECK(rw_order_shuffle(NPD, NSD, NP, NR, NT, 0, 0xC0FFEE, o, N) == N, "shuffle fills");
    memset(seen, 0, sizeof seen);
    for (int i = 0; i < N; i++) {
        CHECK(o[i] >= 0 && o[i] < N, "code %d out of range", o[i]);
        if (o[i] >= 0 && o[i] < N) seen[o[i]]++;
    }
    for (int i = 0; i < N; i++) CHECK(seen[i] == 1, "code %d seen %d times", i, seen[i]);

    /* Reproducible per (seed, rep), different per rep. */
    CHECK(rw_order_shuffle(NPD, NSD, NP, NR, NT, 0, 0xC0FFEE, o2, N) == N, "shuffle again");
    int same = 1;
    for (int i = 0; i < N; i++) if (o[i] != o2[i]) { same = 0; break; }
    CHECK(same, "the same (seed, rep) must give the same order");
    rw_order_shuffle(NPD, NSD, NP, NR, NT, 1, 0xC0FFEE, o2, N);
    same = 1;
    for (int i = 0; i < N; i++) if (o[i] != o2[i]) { same = 0; break; }
    CHECK(!same, "two reps drew the same order");

    /* The encoding, and its decode, round-trip over the whole product. */
    for (int pd = 0; pd < NPD; pd++)
      for (int sd = 0; sd < NSD; sd++)
        for (int p = 0; p < NP; p++)
            for (int r = 0; r < NR; r++)
                for (int t = 0; t < NT; t++) {
                    const int code = ((((pd * NSD + sd) * NP + p) * NR + r) * NT) + t;
                    int aa = -1, bb = -1, pp = -1, rr = -1, tt = -1;
                    rw_order_decode(code, NSD, NP, NR, NT, &aa, &bb, &pp, &rr, &tt);
                    CHECK(aa == pd && bb == sd && pp == p && rr == r && tt == t,
                          "decode(%d) gave %d %d %d %d %d", code, aa, bb, pp, rr, tt);
                }
    /* Every output is optional. */
    rw_order_decode(5, NSD, NP, NR, NT, NULL, NULL, NULL, NULL, NULL);

    CHECK(rw_order_shuffle(NPD, NSD, NP, NR, NT, 0, 1, o, N - 1) < 0,
          "a short buffer is refused");
    CHECK(rw_order_shuffle(0, NSD, NP, NR, NT, 0, 1, o, N) < 0,
          "zero probe directions is refused");
    CHECK(rw_order_shuffle(NPD, 0, NP, NR, NT, 0, 1, o, N) < 0,
          "zero pressure directions is refused");
    CHECK(rw_order_shuffle(NPD, NSD, 0, NR, NT, 0, 1, o, N) < 0,
          "zero paths is refused");
}

/* ---- the ladder is db_plan's, and both arms share it -------------------- */

static void test_ladder(void)
{
    double a[DB_NRUNG], b[DB_NRUNG];
    CHECK(db_ladder_targets(20e9, 40e9, a) == 0, "ladder builds");
    CHECK(db_ladder_targets(40e9, 20e9, b) == 0, "ladder builds either way");
    for (int i = 0; i < DB_NRUNG; i++)
        CHECK(a[i] == b[i], "rung %d: %.4g vs %.4g -- same and diff must share "
              "one absolute ladder", i, a[i], b[i]);
    CHECK(a[0] == 0.0, "rung 0 is parked");
    for (int i = 1; i < DB_NRUNG; i++)
        CHECK(a[i] > a[i - 1], "rung %d does not ascend", i);
    CHECK(fabs(a[3] - 0.50 * 20e9) < 1.0,
          "the 0.50 rung is half the SMALLER ceiling, not of each arm's own");
    CHECK(db_ladder_targets(0.0, 20e9, a) != 0, "a missing ceiling is refused");
    CHECK(db_ladder_targets(20e9, NAN, a) != 0, "a NaN ceiling is refused");

    /* The rung vocabulary the CSV writes. */
    char n[32];
    CHECK(!strcmp(db_rung_name(DB_RUNG_PARKED, n, sizeof n), "parked"), "parked name");
    CHECK(!strcmp(db_rung_name(DB_RUNG_UNPACED, n, sizeof n), "unpaced"), "unpaced name");
    double f;
    CHECK(db_rung_parse("parked", &f) == 0 && f == DB_RUNG_PARKED, "parked parses");
    CHECK(db_rung_parse("0.50", &f) == 0 && fabs(f - 0.50) < 1e-9, "a fraction parses");
    CHECK(db_rung_parse("2.0", &f) != 0, "a fraction above 1 is refused");
}

/* ---- the added gates, with ds §5.10's failure fixtures ------------------ */

/* A cell that passes every gate rw_extra_gates() owns. Every fixture below is
 * this, with exactly one thing broken -- so a test that fails names the one
 * change that broke it. */
static void ok_cell(rw_meas_t *m)
{
    memset(m, 0, sizeof(*m));
    m->fig  = RW_FIG_PATH2;
    m->path = DB_PATH_INTRAC;
    m->pressure_socket = 1;
    m->probe_cpu_in_press = 0;
    m->pressure_dir = RW_DIR_READ;
    m->probe_dir    = RW_DIR_READ;
    m->net_cas_sel     = 1.0e6;
    m->net_cas_opp     = 1.0e4;
    m->net_cas_sel_raw = 1.01e6;
    m->probe_own_cas_sel = 1.0e4;
    m->x_from_sel = 1;
    m->x_probe_subtracted = 1;
    m->parked = 0;
    m->witness_pass = 1;
    m->ran_completion   = rw_probe_completion(RW_DIR_READ, DB_PATH_INTRAC);
    m->opcode_requested = rw_probe_opcode(RW_DIR_READ, DB_PATH_INTRAC);
    m->opcode_observed  = rw_probe_opcode(RW_DIR_READ, DB_PATH_INTRAC);
    m->probe_cas_rd_per_op = 1.02;
    m->probe_cas_wr_per_op = 0.01;
    m->probe_media_blind = 0;
    m->state_ok = m->data_ok = m->complete_ok = 1;
    m->pmon_unavail = 0;
}

/* The same, for a host WRITE probe. */
static void ok_write_cell(rw_meas_t *m)
{
    ok_cell(m);
    m->probe_dir        = RW_DIR_WRITE;
    m->ran_completion   = rw_probe_completion(RW_DIR_WRITE, DB_PATH_INTRAC);
    m->opcode_requested = rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTRAC);
    m->opcode_observed  = m->opcode_requested;
    m->probe_cas_rd_per_op = 0.02;
    m->probe_cas_wr_per_op = 1.01;
}

static void test_gate_topology(void)
{
    rw_meas_t m;
    ok_cell(&m);
    CHECK(rw_extra_gates(&m) == 0, "a clean path2 cell is 0x%x", rw_extra_gates(&m));

    /* Path2's pressure must be S1 host cores; Path4's must be S0. */
    rw_meas_t b = m; b.pressure_socket = 0;
    CHECK(rw_extra_gates(&b) & RW_G_TOPOLOGY, "S0 pressure on a path2 cell was admitted");
    b = m; b.fig = RW_FIG_PATH4; b.path = DB_PATH_INTERC; b.pressure_socket = 0;
    CHECK(rw_extra_gates(&b) == 0, "a clean path4 cell was rejected");
    b.pressure_socket = 1;
    CHECK(rw_extra_gates(&b) & RW_G_TOPOLOGY, "S1 pressure on a path4 cell was admitted");
    b = m; b.pressure_socket = -1;
    CHECK(rw_extra_gates(&b) & RW_G_TOPOLOGY,
          "workers spread over two sockets were admitted");

    /* The path has to belong to the figure it is being drawn in. */
    b = m; b.path = DB_PATH_INTERC;
    CHECK(rw_extra_gates(&b) & RW_G_TOPOLOGY, "InterC in path2 was admitted");
    b = m; b.fig = (rw_fig_t)9;
    CHECK(rw_extra_gates(&b) & RW_G_TOPOLOGY, "a bogus figure was admitted");

    /* The probe core may not also be issuing the pressure it is timing. */
    b = m; b.probe_cpu_in_press = 1;
    CHECK(rw_extra_gates(&b) & RW_G_TOPOLOGY, "the probe core was also a worker");
}

static void test_gate_media_dir(void)
{
    rw_meas_t m;
    ok_cell(&m);

    /* The wiring assertion: x really came from the selected counter. */
    rw_meas_t b = m; b.x_from_sel = 0;
    CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR, "x came from the wrong counter");

    /* A loaded cell that moved no media at all. */
    b = m; b.net_cas_sel = 0.0;
    CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR, "a loaded cell with no media passed");
    b.net_cas_sel = -5.0;
    CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR, "a negative net passed");

    /* THE ONE THAT MATTERS: a write cell whose media traffic is mostly reads.
     * ds §5.2 -- issued stores that never reached the controller as writes
     * (a partial-line store turned into a read-modify-write, say) would draw a
     * write panel out of read traffic, and no issued-op column could see it. */
    b = m; b.pressure_dir = RW_DIR_WRITE;
    b.net_cas_sel = 8.0e5; b.net_cas_opp = 1.0e4; b.net_cas_sel_raw = 8.1e5;
    CHECK(rw_extra_gates(&b) == 0, "a real write cell was rejected");
    b.net_cas_sel = 1.0e4; b.net_cas_opp = 8.0e5;
    CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR,
          "a write cell carrying mostly READ CAS was admitted");
    /* The read panel is NOT symmetric: a read cell may legitimately carry a
     * lot of write traffic (directory writes, writebacks, ds §10 blind 2), so
     * only the numerator has to be positive there. */
    b = m; b.pressure_dir = RW_DIR_READ;
    b.net_cas_sel = 8.0e5; b.net_cas_opp = 9.0e5; b.net_cas_sel_raw = 8.1e5;
    CHECK(!(rw_extra_gates(&b) & RW_G_MEDIA_DIR),
          "a read cell was rejected for carrying write side traffic");

    /* A parked cell owes no media, and a non-witness pass has no CAS at all. */
    b = m; b.parked = 1; b.net_cas_sel = 0.0;
    CHECK(!(rw_extra_gates(&b) & RW_G_MEDIA_DIR), "a parked cell owes no media");
    b = m; b.witness_pass = 0; b.net_cas_sel = 0.0;
    CHECK(!(rw_extra_gates(&b) & RW_G_MEDIA_DIR), "a pass with no CAS counters");

    /* ds §5.5: on a panel where the two directions coincide, x must have the
     * probe's own CAS taken out. Both failure shapes are fixtures. */
    b = m; b.x_probe_subtracted = 0;
    CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR,
          "x kept the probe's own CAS on a same-direction cell");
    b = m; b.net_cas_sel_raw = b.net_cas_sel; b.probe_own_cas_sel = 1.0e4;
    CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR,
          "a subtraction that ran but changed nothing was admitted");
    b = m; b.net_cas_sel_raw = b.net_cas_sel; b.probe_own_cas_sel = 0.0;
    CHECK(!(rw_extra_gates(&b) & RW_G_MEDIA_DIR),
          "a probe that owed no media in this direction must not be forced");
    /* On a CROSS-direction cell the probe lands on the other counter, so the
     * subtraction is not demanded. */
    ok_write_cell(&b);
    b.x_probe_subtracted = 0;
    CHECK(!(rw_extra_gates(&b) & RW_G_MEDIA_DIR),
          "a cross-direction cell was asked to subtract");

    CHECK(rw_extra_gates(NULL) == (RW_G_C_SIDE & ~DB_G_ALL),
          "a NULL measurement must fail every gate this function owns");
}

/* ---- the seven probe gates (ds rev 2 §5.3) ------------------------------ */

static void test_gate_probe(void)
{
    rw_meas_t m, b;
    ok_cell(&m);
    CHECK(rw_extra_gates(&m) == 0, "a clean read cell is 0x%x", rw_extra_gates(&m));
    ok_write_cell(&b);
    CHECK(rw_extra_gates(&b) == 0, "a clean host write cell is 0x%x", rw_extra_gates(&b));

    /* G_PROBE_DIR: the branch that ran must be the branch the cell declares. */
    b = m; b.probe_dir = RW_DIR_WRITE;
    b.opcode_requested = rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTRAC);
    b.opcode_observed  = b.opcode_requested;
    b.probe_cas_rd_per_op = 0.02; b.probe_cas_wr_per_op = 1.01;
    /* ran_completion is still the READ branch's string. */
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_DIR,
          "a write cell that executed the read probe was admitted");
    b = m; b.ran_completion = NULL;
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_DIR, "no completion string is a failure");

    /* G_PROBE_OPCODE. An UNCAPTURED opcode fails: a name nobody watched go out
     * on the wire may not appear in a figure (ds §5.9). */
    b = m; b.opcode_observed = NULL;
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_OPCODE, "an uncaptured opcode was admitted");
    b = m; b.opcode_observed = "RdShared";
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_OPCODE, "requested != observed was admitted");
    /* WrCur cannot be emitted by this CXL 1.1/2.0 IP, so a capture claiming it
     * is a mislabelled capture -- reject it even when the two strings agree. */
    b = m; b.opcode_requested = "WrCur"; b.opcode_observed = "WrCur";
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_OPCODE, "WrCur was admitted");

    /* G_PROBE_MEDIA follows the PROBE's direction, and this is the one rule
     * that inverted between rev 1 and rev 2. */
    b = m; b.probe_cas_rd_per_op = 0.02;
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_MEDIA, "a read probe owing no read CAS passed");
    ok_write_cell(&b); b.probe_cas_wr_per_op = 0.02;
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_MEDIA, "a write probe owing no write CAS passed");
    /* A "write" that was really a read-modify-write reads more than it writes. */
    ok_write_cell(&b); b.probe_cas_wr_per_op = 0.6; b.probe_cas_rd_per_op = 0.9;
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_MEDIA,
          "a write probe that read more than it wrote was admitted");
    /* THE SAME SHAPE ON A READ PROBE IS NOT A FAILURE. A cold read generates
     * no writes, so the write column of its solo windows is somebody else's
     * ambient, and on the busier socket that residual can exceed the one read
     * the probe legitimately owes. 72 of the first campaign's 73 G_PROBE_MEDIA
     * failures were exactly this (rw_plan.c). The own-direction band still
     * applies; only the cross-check is dropped. */
    b = m; b.probe_cas_rd_per_op = 1.01; b.probe_cas_wr_per_op = 1.60;
    CHECK(!(rw_extra_gates(&b) & RW_G_PROBE_MEDIA),
          "a read probe was judged on ambient write traffic it did not cause");
    b = m; b.probe_cas_rd_per_op = 0.20; b.probe_cas_wr_per_op = 0.01;
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_MEDIA,
          "a read probe owing no read CAS must still fail");
    /* A DEVICE row is not judged on per-op ratios at all: a serialized device
     * probe's ambient term is ten to a hundred times its signal (ds §5.7). */
    b = m; b.path = DB_PATH_INTERD;
    b.ran_completion   = rw_probe_completion(RW_DIR_READ, DB_PATH_INTERD);
    b.opcode_requested = rw_probe_opcode(RW_DIR_READ, DB_PATH_INTERD);
    b.opcode_observed  = b.opcode_requested;
    b.probe_cas_rd_per_op = -0.30; b.probe_cas_wr_per_op = -0.44;
    CHECK(!(rw_extra_gates(&b) & RW_G_PROBE_MEDIA),
          "a device row must not be judged on a per-op CAS ratio");
    /* Nor is a host row whose ambient swamped the ratio. */
    b = m; b.probe_media_blind = 1; b.probe_cas_rd_per_op = 0.0;
    CHECK(!(rw_extra_gates(&b) & RW_G_PROBE_MEDIA), "a blind row was judged anyway");

    /* The three evidence bits. */
    b = m; b.state_ok = 0;
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_STATE, "no dirty-state evidence passed");
    b = m; b.data_ok = 0;
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_DATA, "a bad payload readback passed");
    b = m; b.complete_ok = 0;
    CHECK(rw_extra_gates(&b) & RW_G_PROBE_COMPLETE, "a failed completion passed");

    /* G_PMON_AVAIL kills the queue attribution and NOT the curve (ds §8). */
    b = m; b.pmon_unavail = 3;
    CHECK(rw_extra_gates(&b) & RW_G_PMON_AVAIL, "a dead counter passed");
    CHECK((rw_extra_gates(&b) & RW_G_CURVE) == 0,
          "a dead queue counter rejected the latency point as well");
}

static void test_gate_bits_and_names(void)
{
    /* The two added bits must not collide with db_plan's eleven, and G_ALL
     * must be their union -- otherwise rw_gate_names() silently stops at the
     * first bit above the range it walks. */
    const unsigned bits[] = {
        RW_G_TOPOLOGY, RW_G_MEDIA_DIR, RW_G_PROBE_DIR, RW_G_PROBE_OPCODE,
        RW_G_PROBE_MEDIA, RW_G_PROBE_STATE, RW_G_PROBE_DATA,
        RW_G_PROBE_COMPLETE, RW_G_PMON_AVAIL, RW_G_QUEUE_CLASS,
        RW_G_PMON_PASS_MATCH };
    const int nb = (int)(sizeof bits / sizeof bits[0]);
    unsigned acc = 0;
    for (int i = 0; i < nb; i++) {
        CHECK((bits[i] & DB_G_ALL) == 0, "bit 0x%x collides with db_plan", bits[i]);
        CHECK((bits[i] & acc) == 0, "bit 0x%x is a duplicate", bits[i]);
        CHECK((bits[i] & (bits[i] - 1)) == 0, "0x%x is not a single bit", bits[i]);
        acc |= bits[i];
    }
    CHECK(RW_G_ALL == (DB_G_ALL | acc), "G_ALL is not the union of the bits");
    /* The reducer-only bits must be unreachable from the C side, and a dead
     * queue counter must not gate the curve. */
    CHECK((RW_G_C_SIDE & RW_G_QUEUE_CLASS) == 0, "the C side can set G_QUEUE_CLASS");
    CHECK((RW_G_C_SIDE & RW_G_PMON_PASS_MATCH) == 0, "the C side can set PASS_MATCH");
    CHECK((RW_G_C_SIDE & DB_G_CHA_MATCH) == 0, "the C side can set CHA_MATCH");
    CHECK((RW_G_C_SIDE & DB_G_PASS_MATCH) == 0, "the C side can set DB PASS_MATCH");
    CHECK((RW_G_CURVE & RW_G_PMON_AVAIL) == 0,
          "a dead queue counter must not gate the curve");

    unsigned seen = 0;
    for (unsigned bit = 1; bit && bit <= RW_G_ALL; bit <<= 1) {
        if (!(RW_G_ALL & bit)) continue;
        CHECK(strcmp(rw_gate_name(bit), "?") != 0, "bit 0x%x has no name", bit);
        seen |= bit;
    }
    CHECK(seen == RW_G_ALL, "the named bits 0x%x do not cover G_ALL 0x%x", seen, RW_G_ALL);
    CHECK(!strcmp(rw_gate_name(RW_G_TOPOLOGY), "G_TOPOLOGY"), "G_TOPOLOGY name");
    CHECK(!strcmp(rw_gate_name(RW_G_MEDIA_DIR), "G_MEDIA_DIR"), "G_MEDIA_DIR name");
    CHECK(!strcmp(rw_gate_name(DB_G_PATH), "G_PATH"), "db_plan's names come through");
    CHECK(!strcmp(rw_gate_name(0x80000000u), "?"), "an unknown bit names itself ?");

    char b[256];
    CHECK(!strcmp(rw_gate_names(DB_G_PATH | DB_G_RATE, b, sizeof b), "G_PATH|G_RATE"),
          "names read %s", b);
    CHECK(!strcmp(rw_gate_names(RW_G_TOPOLOGY | RW_G_MEDIA_DIR, b, sizeof b),
                  "G_TOPOLOGY|G_MEDIA_DIR"), "names read %s", b);
    CHECK(!strcmp(rw_gate_names(RW_G_PROBE_OPCODE | RW_G_PMON_AVAIL, b, sizeof b),
                  "G_PROBE_OPCODE|G_PMON_AVAIL"), "names read %s", b);
    CHECK(!strcmp(rw_gate_names(0, b, sizeof b), ""), "no bits, no names");
    CHECK(!strcmp(rw_reject_reason(RW_G_MEDIA_DIR | DB_G_RATE), "G_RATE"),
          "reject_reason takes the LOWEST set bit");
    CHECK(!strcmp(rw_reject_reason(0), ""), "a clean cell has no reason");
}

static void test_gates_compose(void)
{
    /* rw_gates() is db_gates() OR the two added bits, and the reducer-only
     * bits are never set on this side (they compare two different cells). */
    db_thresh_t t;
    db_thresh_default(&t);

    db_metrics_t dm;
    memset(&dm, 0, sizeof(dm));
    dm.path = DB_PATH_INTRAC;
    dm.rel = DB_IMC_SAME;
    dm.target_frac = 0.50;
    dm.probe_dir_per_op = 1.0;
    dm.probe_hit_per_op = 0.0;
    dm.probe_cas_per_op = 1.0;
    dm.probe_solo_p50_ns = 120.0;
    dm.imc_share = 0.99; dm.imc_other = 0.01;
    dm.cha_n = 16; dm.cha_zero_members = 0; dm.cha_leak = 0.0; dm.cha_maxdev = 0.05;
    dm.disjoint_ok = 1;
    dm.achieved_bps = 10e9; dm.target_bps = 10e9;
    dm.solo_before_ns = 120.0; dm.solo_after_ns = 120.5;
    dm.dev_cleanup_ok = 1;
    dm.solo_cas_rd = 1.0e5; dm.loaded_cas_rd = 1.0e8;
    dm.ambient_cas_rate = 1.0e5;
    dm.probe_rate = 1.0e7; dm.ambient_dir_rate = 1.0e5;
    dm.witness_pass = 1;

    rw_meas_t m;
    ok_cell(&m);
    CHECK(rw_gates(&dm, &m, &t) == 0, "a clean cell is 0x%x", rw_gates(&dm, &m, &t));
    CHECK(!(rw_gates(&dm, &m, &t) & DB_G_CHA_MATCH),
          "G_CHA_MATCH is the reducer's, never the probe's");
    CHECK(!(rw_gates(&dm, &m, &t) & DB_G_PASS_MATCH),
          "G_PASS_MATCH is the reducer's, never the probe's");

    /* A db_plan failure and an rw failure compose rather than mask. */
    db_metrics_t d2 = dm; d2.imc_share = 0.5;
    rw_meas_t m2 = m; m2.pressure_socket = 0;
    const unsigned g = rw_gates(&d2, &m2, &t);
    CHECK((g & DB_G_IMC_TARGET) && (g & RW_G_TOPOLOGY), "0x%x lost a bit", g);
    /* A NULL cell fails everything either side can judge.
     *
     * The two halves answer differently on purpose, and the asymmetry is
     * db_plan's, not a bug here. db_gates(NULL) returns the WHOLE DB_G_ALL --
     * including its own two reducer-only bits -- because a NULL metrics block
     * means "there is no cell", and every question about it is unanswerable.
     * rw_extra_gates(NULL) returns only the bits IT owns, leaving
     * G_QUEUE_CLASS and G_PMON_PASS_MATCH clear, because those two compare a
     * cell against OTHER cells and the reducer will still have to decide them.
     * So the union is DB_G_ALL plus rw's C-side bits, and a change to either
     * half has to come here deliberately. */
    {
        const unsigned want = DB_G_ALL | (RW_G_C_SIDE & ~DB_G_ALL);
        CHECK(rw_gates(NULL, NULL, NULL) == want,
              "a NULL cell gave 0x%x, expected 0x%x",
              rw_gates(NULL, NULL, NULL), want);
        CHECK((rw_extra_gates(NULL) & RW_G_QUEUE_CLASS) == 0,
              "rw_extra_gates(NULL) set a reducer-only bit");
        CHECK((rw_extra_gates(NULL) & RW_G_PMON_PASS_MATCH) == 0,
              "rw_extra_gates(NULL) set a reducer-only bit");
    }
}

/* ---- the frozen schema -------------------------------------------------- */

static void test_csv(void)
{
    CHECK(rw_csv_count_fields(RW_CSV_HEADER) == RW_CSV_NCOL,
          "header has %d fields, expected %d",
          rw_csv_count_fields(RW_CSV_HEADER), RW_CSV_NCOL);
    CHECK(RW_CSV_NCOL == RW_CSV_NADD_HEAD + DB_CSV_NCOL + RW_CSV_NADD_TAIL,
          "the width is the identity block + db_plan's row + the additions");
    CHECK(rw_csv_count_fields(NULL) == -1, "NULL counts as -1");

    /* The identity block opens the header: a reader keys on these two columns
     * to tell this design from the one it replaced (ds §11). */
    {
        static const char idblk[] =
            "experiment,rw_schema_version,panel,figure,probe_dir,"
            "pressure_dir,line_id,";
        CHECK(!strncmp(RW_CSV_HEADER, idblk, sizeof(idblk) - 1),
              "the identity block must open the header");
    }
    /* THE ID MOVED WITH THE DESIGN, not just the schema number. A schema bump
     * alone would let a reducer accept a v3 row and invent `probe_dir = read`
     * for it -- true of the data, and wrong for the panel, because rev 1 took
     * its x without the probe-own-CAS correction (ds §5.5). */
    CHECK(!strcmp(RW_EXPERIMENT_ID, "dram_rw_bwlat.p24.v4"), "the experiment id");
    CHECK(strcmp(RW_EXPERIMENT_ID, "dram_rw_bwlat.p24.v3") != 0,
          "the rev-1 id must not be reachable");
    CHECK(RW_SCHEMA_VERSION == 5,
          "RW_SCHEMA_VERSION is %d, not 5 -- a bump needs this test updated "
          "deliberately, and the reducer with it", RW_SCHEMA_VERSION);

    const char *must[] = {
        "experiment", "rw_schema_version", "panel", "figure",
        "probe_dir", "pressure_dir", "line_id",
        "probe_requester_kind", "probe_requester_socket",
        "probe_opcode_requested", "probe_opcode_observed",
        "probe_completion", "probe_seed_state",
        "pressure_requester_kind", "pressure_requester_socket", "pressure_opcode",
        "x_witness", "cha_witness", "pressure_cha_planned",
        "opposite_gbps", "net_imc_cas_opp",
        "press_group", "press_starved", "press_wraps",
        "pressure_dram_gbps", "net_imc_cas_rd", "net_imc_cas_wr",
        "delta_latency_ns", "solo_interp_ns", "pressure_cha_vector",
        "gate_mask", "admitted", "reject_reason", "witness_blind",
        "net_imc_cas_sel_raw", "probe_own_cas_sel", "probe_own_cas_opp",
        "probe_state_ok", "probe_data_ok", "probe_complete_ok",
        "dev_bstat_aw_fire", "dev_bstat_w_fire", "dev_bstat_b_fire",
        "dev_barrier_bad", "curve_admitted", "pmon_admitted",
    };
    for (size_t i = 0; i < sizeof must / sizeof must[0]; i++)
        CHECK(strstr(RW_CSV_HEADER, must[i]) != NULL, "column %s is missing", must[i]);

    /* The withdrawn design's vocabulary, asserted ABSENT (ds §11). */
    /* `WOWrInvF` has LEFT this list. Since 2026-09-01 it is the device write
     * probe's real, captured opcode (ds §2.1) -- it is still not a COLUMN
     * name, which is what this list checks, but asserting it absent as a
     * concept would now be asserting the opposite of the design. `WrCur`
     * stays: this CXL 1.1/2.0 IP cannot emit it at all. `traffic_dir` joins
     * the list, because rev 1 used that one name for two different axes. */
    const char *never[] = {
        "LH-HDM", "RH-HDM", "d_hdm_hb", "hdm", "imc_placement", "mixed",
        "soft_ops", "WrCur", "traffic_dir", "row_id", "figure_set", "SS", "DD",
    };
    for (size_t i = 0; i < sizeof never / sizeof never[0]; i++)
        CHECK(strstr(RW_CSV_HEADER, never[i]) == NULL,
              "the withdrawn design's \"%s\" is back in the header", never[i]);

    /* No empty or duplicated column name. */
    {
        char h[4096];
        snprintf(h, sizeof h, "%s", RW_CSV_HEADER);
        char *names[256];
        int n = 0;
        char *save = NULL;
        for (char *t = strtok_r(h, ",", &save); t && n < 256; t = strtok_r(NULL, ",", &save))
            names[n++] = t;
        CHECK(n == RW_CSV_NCOL, "tokenised %d names, expected %d", n, RW_CSV_NCOL);
        for (int i = 0; i < n; i++) {
            CHECK(names[i][0] != 0, "column %d is empty", i);
            for (int j = i + 1; j < n; j++)
                CHECK(strcmp(names[i], names[j]) != 0,
                      "column \"%s\" appears at %d and %d", names[i], i, j);
        }
    }

    /* An empty row keeps the width and writes every NaN as the EMPTY field: a
     * counter that never opened must never read back as a measured zero. */
    rw_row_t r;
    rw_row_init(&r);
    CHECK(isnan(r.db.delta_latency_ns), "delta starts NaN");
    CHECK(isnan(r.db.pressure_dram_gbps), "x starts NaN");
    CHECK(isnan(r.opposite_gbps), "opposite_gbps starts NaN");
    CHECK(r.pressure_requester_socket == -1, "the pressure socket starts unknown");
    CHECK(r.pressure_cha_planned && r.pressure_cha_planned[0] == 0,
          "the planned vector starts empty, never as a fake uniform one");
    CHECK(!strcmp(r.pressure_requester_kind, "host_core"),
          "the pressure is a host core in every cell of this design");

    char buf[8192];
    int need = rw_row_fmt(&r, buf, sizeof buf);
    CHECK(need > 0 && need < (int)sizeof buf, "an empty row fits (%d)", need);
    CHECK(rw_csv_count_fields(buf) == RW_CSV_NCOL,
          "an empty row has %d fields, expected %d",
          rw_csv_count_fields(buf), RW_CSV_NCOL);
    CHECK(strstr(buf, "nan") == NULL && strstr(buf, "NaN") == NULL,
          "a NaN leaked into the row as text");
    CHECK(strchr(buf, '\n') == NULL, "the row carries no newline");
    CHECK(strstr(buf, ",,") != NULL, "a NaN is written as the EMPTY field");
    CHECK(strstr(buf, RW_EXPERIMENT_ID) == buf, "the row opens with the experiment id");

    /* A populated row: the identity block, the direction-derived strings and
     * the values all land where the header says. */
    r.fig = RW_FIG_PATH4;
    r.probe_dir    = RW_DIR_WRITE;
    r.pressure_dir = RW_DIR_WRITE;
    r.db.path = DB_PATH_INTERCD;
    r.db.rel  = DB_IMC_DIFF;
    r.db.requester_socket = 1;
    r.pressure_requester_socket = 0;
    r.db.pressure_dram_gbps = 12.25;
    r.db.delta_latency_ns = -0.5;
    r.opposite_gbps = 3.5;
    r.press_group = 32;
    r.press_wraps = 0;
    need = rw_row_fmt(&r, buf, sizeof buf);
    CHECK(need > 0 && need < (int)sizeof buf, "a populated row fits");
    CHECK(rw_csv_count_fields(buf) == RW_CSV_NCOL, "populated row width");
    CHECK(strstr(buf, ",path4_probe_write_pressure_write,path4,write,write,"
                      "InterCD-diff,cxl_device,1,WOWrInvF,,wowrinvf_barrier,"
                      "cold,host_core,0,nt_store,") != NULL,
          "identity block reads %.180s", buf);
    CHECK(strstr(buf, "imc_cas_wr,planned,") != NULL,
          "the write row's x and CHA witnesses sit side by side");
    CHECK(strstr(buf, "12.25") != NULL, "the x value");
    CHECK(strstr(buf, "-0.5") != NULL, "a negative delta survives");
    CHECK(strstr(buf, "WrCur") == NULL, "a row named WrCur");

    /* THE TWO AXES MUST STAY INDEPENDENT IN THE ROW. A write probe under READ
     * pressure has to say scatter_read / imc_cas_rd / measured -- if the
     * pressure columns quietly followed probe_dir, all four cross-direction
     * panels would be mislabelled and every gate would still pass. */
    r.pressure_dir = RW_DIR_READ;
    need = rw_row_fmt(&r, buf, sizeof buf);
    CHECK(need > 0, "the cross-direction row fits");
    CHECK(strstr(buf, ",path4_probe_write_pressure_read,path4,write,read,") != NULL,
          "cross panel id reads %.120s", buf);
    CHECK(strstr(buf, "scatter_read") != NULL,
          "the pressure opcode followed probe_dir instead of pressure_dir");
    CHECK(strstr(buf, "imc_cas_rd,measured,") != NULL,
          "the x/CHA witnesses followed probe_dir instead of pressure_dir");
    CHECK(strstr(buf, "WOWrInvF") != NULL,
          "the probe opcode stopped following probe_dir");

    /* The observed opcode is EMPTY until a capture fills it, never a copy of
     * the requested one -- that would make G_PROBE_OPCODE self-satisfying. */
    {
        rw_row_t r2;
        rw_row_init(&r2);
        CHECK(r2.probe_opcode_observed && r2.probe_opcode_observed[0] == 0,
              "probe_opcode_observed must start EMPTY");
    }

    r.pressure_dir = RW_DIR_WRITE;
    need = rw_row_fmt(&r, buf, sizeof buf);
    CHECK(rw_row_fmt(&r, buf, 8) == need,
          "a short buffer still reports the byte count it needed");
    CHECK(rw_row_fmt(NULL, buf, sizeof buf) == -1, "NULL is refused");
}

int main(void)
{
    printf("rw_plan_test\n");
    test_dir_axes();
    test_figures();
    test_four_lines_per_figure();
    test_identities();
    test_order();
    test_ladder();
    test_gate_topology();
    test_gate_media_dir();
    test_gate_probe();
    test_gate_bits_and_names();
    test_gates_compose();
    test_csv();
    if (fails) { printf("FAILED: %d check(s)\n", fails); return 1; }
    printf("  ok\n");
    return 0;
}
