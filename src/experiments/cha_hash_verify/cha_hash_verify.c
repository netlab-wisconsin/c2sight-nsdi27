/**
 * File: src/experiments/cha_hash_verify/cha_hash_verify.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   Part A of doc/specs/2026-08-22-cha-hash-verify-ds.zh.md: does the
 *   reverse-engineered PA->CHA slice hash hold OUTSIDE the one 1 GiB window
 *   it was measured in?
 *
 *   The map in log/addr_map/<run>/addr_map.txt is a 24-entry XOR delta table
 *   over PA[29:6] plus ONE constant, base_cha, belonging to the window it was
 *   measured in. Everything published about it -- 532/532 compositions,
 *   6565/6565 cha_sieve lines, 8/8 cha_hash_probe lines -- lives inside that
 *   window or a sibling of it. Three questions are therefore still open, and
 *   this binary is the three of them:
 *
 *     windows   (A1) One hammer per 1 GiB window of installed DRAM, so every
 *               window's base_cha is a MEASUREMENT. The set of
 *               (win_id, base_cha) pairs is what python/experiments/
 *               cha_hash_verify/fit_hi_delta.py fits a GF(2) high table to;
 *               whether that fit closes is the answer to "is the hash XOR
 *               above bit 29 too".
 *     random    (A2) Predict, then measure, on random lines in random
 *               windows on 4 KiB pages -- the delta table applied where it
 *               was never tested. base_cha comes from A1's MEASURED value,
 *               not from the fit, so this tests the low table alone.
 *     requester (A3) The same PA hammered from a socket-0 core and from a
 *               socket-1 core. The hash is a function a requester applies to
 *               a PA to pick a CHA on ITS OWN socket; whether the two sockets
 *               apply the same function decides whether an SF-busy interC row
 *               can enumerate one pool and use it on both sides.
 *
 *   WHAT IS NOT HERE. The 24-bit single-flip scan is not repeated -- that
 *   needs a 1 GiB hugepage and re_addr_map_probe --mode slice-scan already
 *   owns it. The set index is not touched: that is part B of the design doc
 *   and it runs out of re_addr_map_probe. The device requester arm is
 *   cha_hash_probe --mode dev, also not rewritten here.
 *
 *   MEMORY. A1 needs pages spread over as many 1 GiB windows as possible, so
 *   it allocates --gib-per-node of 4 KiB pages per node and keeps only what
 *   the walk needs. plat_buf_alloc() mlocks, which is why the default is a
 *   fraction of MemAvailable and why the two nodes are done one at a time and
 *   freed in between rather than held together.
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "exp.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_report.h"

#define LINE        64u
#define GIB         (1024ULL * 1024 * 1024)
#define WIN_SHIFT   30
/* Direct-indexed window table. 8192 windows = 8 TiB of PA space, which is far
 * above anything this SKU can address and still only a few MiB of table. A PA
 * above it is counted and dropped rather than silently folded onto win 0. */
#define WIN_MAX     8192
#define PAGES_PER_WIN_MAX 64
#define A3_MAX      1024

/* ------------------------------------------------------------- plumbing --- */

static plat_report_t *G_REP = NULL;
static FILE          *G_LOG = NULL;

static void say(const char *fmt, ...)
{
    va_list ap;
    char buf[1024];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (G_REP) plat_report_say(G_REP, "%s", buf);
    else       fputs(buf, stdout);
    if (G_LOG) { fputs(buf, G_LOG); fflush(G_LOG); }
}

static FILE *csv_open(exp_ctx_t *ctx, const char *name, const char *hdr)
{
    if (!ctx->out_dir) return NULL;
    char dir[1024], path[1280];
    snprintf(dir, sizeof dir, "%s/csv", ctx->out_dir);
    mkdir(dir, 0777);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "[chv] csv open failed: %s\n", path); return NULL; }
    fputs(hdr, f);
    return f;
}

/* ---------------------------------------------------------- the options --- */

static const char *g_mode        = "all";
static const char *g_page        = "4k";
static const char *g_nodes       = "0,1";
static long long   g_gib         = 24;
static int         g_per_win     = 64;
static int         g_pages_win   = 16;
static int         g_k           = 1500;
static int         g_reps        = 3;
static int         g_a3_lines    = 256;
static int         g_cpu_s0      = 4;
static int         g_cpu_s1      = 36;
static const char *g_map_in      = NULL;
static long long   g_seed        = 20260822;
static const char *g_label       = "run";

static const plat_opt_t OPTS[] = {
    { "mode",         PLAT_OPT_STR, &g_mode,      "windows | random | requester | all (default all)" },
    { "nodes",        PLAT_OPT_STR, &g_nodes,     "comma list of NUMA nodes to census (default 0,1)" },
    { "page",         PLAT_OPT_STR, &g_page,      "4k | 2m | 1g -- page size to allocate with (default 4k). 2m/1g need a reserved hugetlb pool and are the ONLY way to reach a window whose 4 KiB pages are all inside one (design doc 2026-08-22-cha-hash-hi §5 gate V3)" },
    { "gib-per-node", PLAT_OPT_U64, &g_gib,       "GiB of 4 KiB pages to allocate per node (default 24)" },
    { "per-win",      PLAT_OPT_INT, &g_per_win,   "random lines per window for the predict-then-measure arm (default 64)" },
    { "pages-per-win",PLAT_OPT_INT, &g_pages_win, "distinct 4 KiB pages kept per window (default 16)" },
    { "k",            PLAT_OPT_INT, &g_k,         "load+CLFLUSH iterations per CHA hammer (default 1500)" },
    { "reps",         PLAT_OPT_INT, &g_reps,      "majority-vote hammers for A1 and for a mismatch recheck (default 3)" },
    { "a3-lines",     PLAT_OPT_INT, &g_a3_lines,  "lines per node hammered from BOTH sockets (default 256)" },
    { "cpu-s0",       PLAT_OPT_INT, &g_cpu_s0,    "requester core on socket 0 (default 4)" },
    { "cpu-s1",       PLAT_OPT_INT, &g_cpu_s1,    "requester core on socket 1 (default 36)" },
    { "map",          PLAT_OPT_STR, &g_map_in,    "addr_map.txt holding the delta table under test (required)" },
    { "seed",         PLAT_OPT_U64, &g_seed,      "PRNG seed for line selection (default 20260822)" },
    { "label",        PLAT_OPT_STR, &g_label,     "free-text run label for the manifest" },
    { NULL, 0, NULL, NULL }
};

static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1, .unfreeze_pmon = 1 };

/* Slot 0 locates the HOME slice of a demand read; slot 1 is the independent
 * witness. Same pair re_addr_map_probe uses, and for the same reason: when
 * the two disagree the line is not localized and the run says so instead of
 * picking one. */
enum { SL_REQ_RD = 0, SL_TOR_IA, SL_NSLOT };
static const plat_cha_evt_t EVT[PLAT_CHA_SLOTS] = {
    { "REQ_RD", CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS, 0 },
    { "TOR_IA", CHA_EV_TOR_INSERTS, TOR_UMASK_IA, (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
    { "REQ_RD2",CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS, 0 },
    { "TOR_IA2",CHA_EV_TOR_INSERTS, TOR_UMASK_IA, (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
};

static plat_cha_t     *g_cha = NULL;
static plat_addr_map_t g_map;

/* ------------------------------------------------------------ the walk ----- */

typedef struct {
    void    *virt;
    uint64_t phys;
} page_t;

typedef struct {
    uint32_t win;
    uint32_t npages;      /* pages KEPT (capped at --pages-per-win)          */
    uint64_t seen;        /* pages of this window the allocation actually held */
    page_t   pg[PAGES_PER_WIN_MAX];
    int      base_cha;    /* -1 until A1 measured it                         */
    int      cha_meas;
    int64_t  hit, runner;
} win_t;

static win_t *g_win = NULL;      /* WIN_MAX entries, direct-indexed          */
static uint32_t *g_wlist = NULL; /* the covered window ids, ascending        */
static int       g_nwin = 0;

/* xorshift64* -- a named, seeded generator so a rerun picks the SAME lines.
 * rand() would make "the mismatch is at this PA" unreproducible. */
static uint64_t g_rng;
static uint64_t rng_next(void)
{
    g_rng ^= g_rng >> 12; g_rng ^= g_rng << 25; g_rng ^= g_rng >> 27;
    return g_rng * 2685821657736338717ULL;
}

static int parse_nodes(const char *s, int *out, int max)
{
    int n = 0;
    const char *p = s;
    while (*p && n < max) {
        char *e = NULL;
        long v = strtol(p, &e, 10);
        if (e == p || v < 0 || v > 63) return -1;
        out[n++] = (int)v;
        if (*e == ',') p = e + 1;
        else if (*e == '\0') break;
        else return -1;
    }
    return n ? n : -1;
}

/* Fill g_win/g_wlist from a buffer's chunk list. Returns pages dropped for
 * being above WIN_MAX. */
static uint64_t index_windows(const plat_buf_t *b, uint64_t *pages_total)
{
    uint64_t dropped = 0, total = 0;
    g_nwin = 0;
    for (size_t c = 0; c < b->nchunks; c++) {
        const plat_chunk_t *ch = &b->chunks[c];
        for (uint64_t off = 0; off + 4096 <= ch->bytes; off += 4096) {
            uint64_t pa = ch->phys + off;
            uint64_t w  = pa >> WIN_SHIFT;
            total++;
            if (w >= WIN_MAX) { dropped++; continue; }
            win_t *W = &g_win[w];
            if (W->seen == 0) {
                W->win = (uint32_t)w;
                W->base_cha = -1;
                g_wlist[g_nwin++] = (uint32_t)w;
            }
            W->seen++;
            if ((int)W->npages < g_pages_win) {
                W->pg[W->npages].virt = (char *)ch->virt + off;
                W->pg[W->npages].phys = pa;
                W->npages++;
            }
        }
    }
    /* Ascending window order makes the CSV readable as a memory map. */
    for (int i = 1; i < g_nwin; i++) {
        uint32_t v = g_wlist[i];
        int j = i - 1;
        while (j >= 0 && g_wlist[j] > v) { g_wlist[j + 1] = g_wlist[j]; j--; }
        g_wlist[j + 1] = v;
    }
    if (pages_total) *pages_total = total;
    return dropped;
}

/* --------------------------------------------------------- measurement ---- */

/* Majority over @reps hammers of slot SL_REQ_RD. Returns the CHA id, or -1
 * when no slice dominated or the repeats disagreed. */
static int measure_cha(volatile uint64_t *va, int sock, int slot, int reps,
                       int64_t *hit_out, int64_t *run_out)
{
    int vote[PLAT_CHA_MAX];
    memset(vote, 0, sizeof vote);
    int64_t hit = 0, run = 0;
    int any = 0;
    for (int i = 0; i < reps; i++) {
        int64_t h = 0, s = 0;
        int c = plat_addr_cha_probe(g_cha, sock, slot, va, g_k, &h, &s);
        if (c >= 0 && c < PLAT_CHA_MAX) { vote[c]++; any = 1; hit = h; run = s; }
    }
    if (hit_out) *hit_out = hit;
    if (run_out) *run_out = run;
    if (!any) return -1;
    int best = -1, bv = 0, tie = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        if (vote[i] > bv) { bv = vote[i]; best = i; tie = 0; }
        else if (vote[i] == bv && bv) tie = 1;
    }
    if (tie || bv * 2 <= reps) return -1;
    return best;
}

/* ------------------------------------------------------------- the arms --- */

typedef struct {
    int wins_covered, wins_localized, wins_unloc;
    int rnd_n, rnd_unloc, rnd_mismatch, rnd_phantom;
    int a3_n, a3_same, a3_unloc;
    int a3_home_same, a3_home_unloc;
    int phantom_win;
} tally_t;

static void arm_windows(FILE *csv, int node, int sock, tally_t *T)
{
    for (int i = 0; i < g_nwin; i++) {
        win_t *W = &g_win[g_wlist[i]];
        if (W->npages == 0) continue;
        T->wins_covered++;
        volatile uint64_t *va = (volatile uint64_t *)W->pg[0].virt;
        uint64_t pa = W->pg[0].phys;
        int64_t hit = 0, run = 0;
        int c = measure_cha(va, sock, SL_REQ_RD, g_reps, &hit, &run);
        W->cha_meas = c;
        W->hit = hit; W->runner = run;
        int low = plat_addr_low_xor(&g_map, pa);
        if (c < 0 || low < 0) {
            T->wins_unloc++;
            W->base_cha = -1;
        } else {
            T->wins_localized++;
            W->base_cha = c ^ low;
            if (c >= 32) T->phantom_win++;
        }
        if (csv)
            fprintf(csv, "%d,%u,0x%llx,0x%llx,%d,%lld,%lld,%d,%d\n",
                    node, W->win, (unsigned long long)(((uint64_t)W->win) << WIN_SHIFT),
                    (unsigned long long)pa, c, (long long)hit, (long long)run,
                    W->base_cha, c >= 0 ? 1 : 0);
    }
}

static void arm_random(FILE *csv, int node, int sock, tally_t *T)
{
    for (int i = 0; i < g_nwin; i++) {
        win_t *W = &g_win[g_wlist[i]];
        if (W->base_cha < 0 || W->npages == 0) continue;
        for (int s = 0; s < g_per_win; s++) {
            const page_t *P = &W->pg[(uint32_t)s % W->npages];
            uint64_t off = (rng_next() % (4096u / LINE)) * LINE;
            uint64_t pa  = P->phys + off;
            volatile uint64_t *va = (volatile uint64_t *)((char *)P->virt + off);
            int low = plat_addr_low_xor(&g_map, pa);
            if (low < 0) continue;
            int pred = W->base_cha ^ low;
            int64_t hit = 0, run = 0;
            int c = measure_cha(va, sock, SL_REQ_RD, 1, &hit, &run);
            int reps_used = 1, mism = 0;
            if (c >= 0 && c != pred) {
                /* A single hammer that disagrees is a candidate, not a
                 * finding: V4 says re-measure it before it counts. */
                c = measure_cha(va, sock, SL_REQ_RD, g_reps, &hit, &run);
                reps_used = 1 + g_reps;
            }
            T->rnd_n++;
            if (c < 0) T->rnd_unloc++;
            else {
                if (c >= 32) T->rnd_phantom++;
                if (c != pred) { mism = 1; T->rnd_mismatch++; }
            }
            if (csv)
                fprintf(csv, "%d,%u,0x%llx,%d,%d,%lld,%lld,%d,%d,%d\n",
                        node, W->win, (unsigned long long)pa, pred, c,
                        (long long)hit, (long long)run,
                        c >= 0 ? 1 : 0, mism, reps_used);
        }
    }
}

typedef struct { uint64_t pa; volatile uint64_t *va; uint32_t win; } a3_line_t;

/* A3 uses TWO different events, and the difference is the whole point.
 *
 *   cha_s0 / cha_s1  -- TOR_INSERTS.IA on the REQUESTER's own socket. This is
 *       the CHA that serves the requesting core, which is the thing an
 *       SF-busy interC row has to enumerate: the socket-0 pool and the
 *       socket-1 pool are two different sets of CHAs and the question is
 *       whether one PA picks the same index in both.
 *       REQUESTS.READS cannot answer it -- it counts at the HOME CHA, so for
 *       node-1 memory hammered from a socket-0 core every socket-0 counter
 *       reads zero and the line comes back unlocalized. That is not a null
 *       result, it is the wrong event; the first smoke run showed it as
 *       8/8 unlocalized with m_s0 = 0.
 *
 *   home_from_s0 / home_from_s1 -- REQUESTS.READS on the HOME socket, taken
 *       from each requester in turn. The control: the home slice of a PA must
 *       not depend on who asked for it.
 */
static void arm_requester(FILE *csv, FILE *hcsv, int node, int hsock, tally_t *T)
{
    static a3_line_t L[A3_MAX];
    int n = g_a3_lines > A3_MAX ? A3_MAX : g_a3_lines;
    int have = 0;
    if (g_nwin == 0) return;
    for (int i = 0; i < n; i++) {
        win_t *W = &g_win[g_wlist[rng_next() % (uint64_t)g_nwin]];
        if (W->npages == 0) continue;
        const page_t *P = &W->pg[rng_next() % W->npages];
        uint64_t off = (rng_next() % (4096u / LINE)) * LINE;
        L[have].pa  = P->phys + off;
        L[have].va  = (volatile uint64_t *)((char *)P->virt + off);
        L[have].win = W->win;
        have++;
    }

    static int  c0[A3_MAX], c1[A3_MAX], h0[A3_MAX], h1[A3_MAX];
    static int64_t m0[A3_MAX], m1[A3_MAX];
    /* Socket-outer, line-inner: plat_cpu_pin_and_ramp() can spend seconds
     * getting a core off its idle ratio, and doing it per line would cost
     * more than the whole arm. */
    plat_cpu_pin_and_ramp(g_cpu_s0);
    for (int i = 0; i < have; i++) {
        int64_t r = 0;
        c0[i] = measure_cha(L[i].va, 0, SL_TOR_IA, g_reps, &m0[i], &r);
        h0[i] = measure_cha(L[i].va, hsock, SL_REQ_RD, g_reps, NULL, NULL);
    }
    plat_cpu_pin_and_ramp(g_cpu_s1);
    for (int i = 0; i < have; i++) {
        int64_t r = 0;
        c1[i] = measure_cha(L[i].va, 1, SL_TOR_IA, g_reps, &m1[i], &r);
        h1[i] = measure_cha(L[i].va, hsock, SL_REQ_RD, g_reps, NULL, NULL);
    }

    for (int i = 0; i < have; i++) {
        T->a3_n++;
        int same = (c0[i] >= 0 && c1[i] >= 0 && c0[i] == c1[i]);
        if (c0[i] < 0 || c1[i] < 0) T->a3_unloc++;
        else if (same) T->a3_same++;
        int hsame = (h0[i] >= 0 && h1[i] >= 0 && h0[i] == h1[i]);
        if (h0[i] < 0 || h1[i] < 0) T->a3_home_unloc++;
        else if (hsame) T->a3_home_same++;
        if (csv)
            fprintf(csv, "%d,%u,0x%llx,%d,%d,,%lld,%lld,,%d,\n",
                    node, L[i].win, (unsigned long long)L[i].pa,
                    c0[i], c1[i], (long long)m0[i], (long long)m1[i], same);
        if (hcsv)
            fprintf(hcsv, "%d,%u,0x%llx,%d,%d,%d,%d\n",
                    node, L[i].win, (unsigned long long)L[i].pa, hsock,
                    h0[i], h1[i], hsame);
    }
}

/* --------------------------------------------------------------- main ----- */

static int mode_of(const char *s, int *w, int *r, int *q)
{
    if      (!strcmp(s, "windows"))   { *w = 1; *r = 0; *q = 0; }
    else if (!strcmp(s, "random"))    { *w = 1; *r = 1; *q = 0; }
    else if (!strcmp(s, "requester")) { *w = 1; *r = 0; *q = 1; }
    else if (!strcmp(s, "all"))       { *w = 1; *r = 1; *q = 1; }
    else return -1;
    return 0;
}

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "cha_hash_verify",
        "Does the measured PA->CHA XOR delta table hold across every 1 GiB "
        "window of installed DRAM, on random 4 KiB-paged lines, and from both "
        "sockets? (host-only)", OPTS, &PRE);
    if (!ctx) return 1;
    G_REP = ctx->rep;
    G_LOG = plat_report_raw(ctx->rep, "run.log");

    int do_win = 0, do_rnd = 0, do_req = 0;
    if (mode_of(g_mode, &do_win, &do_rnd, &do_req) != 0) {
        fprintf(stderr, "bad --mode %s (windows | random | requester | all)\n", g_mode);
        return exp_finish(ctx) || 1;
    }
    int nodes[8];
    int nnode = parse_nodes(g_nodes, nodes, 8);
    if (nnode < 0) {
        fprintf(stderr, "bad --nodes %s\n", g_nodes);
        return exp_finish(ctx) || 1;
    }
    plat_page_t page = PLAT_PAGE_4K;
    if      (!strcmp(g_page, "4k") || !strcmp(g_page, "4K")) page = PLAT_PAGE_4K;
    else if (!strcmp(g_page, "2m") || !strcmp(g_page, "2M")) page = PLAT_PAGE_2M;
    else if (!strcmp(g_page, "1g") || !strcmp(g_page, "1G")) page = PLAT_PAGE_1G;
    else {
        fprintf(stderr, "bad --page %s (4k | 2m | 1g)\n", g_page);
        return exp_finish(ctx) || 1;
    }
    if (g_per_win < 0 || g_per_win > 4096 ||
        g_pages_win < 1 || g_pages_win > PAGES_PER_WIN_MAX ||
        g_reps < 1 || g_reps > 15 || g_k < 64 ||
        g_a3_lines < 0 || g_a3_lines > A3_MAX || g_gib < 1) {
        fprintf(stderr, "bad --per-win/--pages-per-win/--reps/--k/--a3-lines/"
                        "--gib-per-node\n");
        return exp_finish(ctx) || 1;
    }
    plat_report_kv(ctx->rep, "label", "%s", g_label);
    plat_report_kv(ctx->rep, "suite", "cha_hash_verify");
    plat_report_kv(ctx->rep, "page", "%s", g_page);

    if (ctx->dry_run) {
        say("[dry-run] cha_hash_verify mode=%s nodes=%s page=%s gib_per_node=%lld "
            "per_win=%d pages_per_win=%d k=%d reps=%d a3_lines=%d "
            "cpu_s0=%d cpu_s1=%d map=%s\n",
            g_mode, g_nodes, g_page, g_gib, g_per_win, g_pages_win, g_k, g_reps,
            g_a3_lines, g_cpu_s0, g_cpu_s1, g_map_in ? g_map_in : "(none)");
        say("[dry-run] out-dir=%s\n", ctx->out_dir ? ctx->out_dir : "(none)");
        return exp_finish(ctx) || 0;
    }

    if (!g_map_in) {
        fprintf(stderr, "--map is required: this probe TESTS a delta table, it "
                        "does not measure one (that is re_addr_map_probe "
                        "--mode slice-scan)\n");
        return exp_finish(ctx) || 1;
    }
    plat_addr_map_init(&g_map);
    if (plat_addr_map_load(&g_map, g_map_in) != 0 || g_map.base_cha < 0) {
        fprintf(stderr, "cannot load a usable map from %s\n", g_map_in);
        return exp_finish(ctx) || 1;
    }
    plat_report_kv(ctx->rep, "map_path", "%s", g_map_in);
    plat_report_kv(ctx->rep, "map_base_pa", "0x%llx", (unsigned long long)g_map.base_pa);
    plat_report_kv_int(ctx->rep, "map_base_cha", g_map.base_cha);
    plat_report_kv_int(ctx->rep, "map_linear", g_map.linear);
    {
        /* The delta table verbatim in the manifest: the run is only auditable
         * if the table it tested is IN it, not referenced by a path that a
         * later run can overwrite. */
        char t[512]; int p = 0;
        for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI && p < 480; b++)
            p += snprintf(t + p, sizeof t - p, "%d:%d ", b, g_map.delta[b]);
        plat_report_kv(ctx->rep, "map_delta", "%s", t);
    }

    long long pf0 = plat_cpu_prefetch_read(g_cpu_s1);
    plat_report_kv(ctx->rep, "msr_1a4_before_run", "0x%llx", (unsigned long long)pf0);
    say("[chv] MSR 0x1a4 as found on cpu%d = 0x%llx (restored on every exit path)\n",
        g_cpu_s1, (unsigned long long)pf0);
    if (plat_cpu_pkg(g_cpu_s0) != 0 || plat_cpu_pkg(g_cpu_s1) != 1) {
        fprintf(stderr, "--cpu-s0 %d / --cpu-s1 %d are not on packages 0 / 1\n",
                g_cpu_s0, g_cpu_s1);
        return exp_finish(ctx) || 1;
    }
    plat_cpu_prefetch_off(g_cpu_s0);
    plat_cpu_prefetch_off(g_cpu_s1);

    g_cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!g_cha) {
        fprintf(stderr, "plat_cha_open failed (sudo? modprobe msr?)\n");
        return exp_finish(ctx) || 1;
    }
    plat_cha_uncore_pin(g_cha, 0);
    if (plat_cha_program(g_cha, EVT, SL_NSLOT) < 0) {
        fprintf(stderr, "plat_cha_program failed\n");
        plat_cha_close(g_cha);
        return exp_finish(ctx) || 1;
    }
    {
        int act[PLAT_CHA_MAX];
        for (int s = 0; s < PLAT_CHA_SOCKETS; s++) {
            int n = plat_cha_active_list(g_cha, s, act, PLAT_CHA_MAX);
            say("[chv] socket %d has %d active CHA slices\n", s, n);
            plat_report_kv_int(ctx->rep, s ? "cha_active_s1" : "cha_active_s0", n);
        }
    }

    g_win   = calloc(WIN_MAX, sizeof *g_win);
    g_wlist = calloc(WIN_MAX, sizeof *g_wlist);
    if (!g_win || !g_wlist) {
        fprintf(stderr, "out of memory for the window table\n");
        plat_cha_close(g_cha);
        return exp_finish(ctx) || 1;
    }

    FILE *cw = do_win ? csv_open(ctx, "windows.csv",
        "node,win_id,win_base_pa,probe_pa,cha_meas,margin_win,margin_runner,base_cha,localized\n") : NULL;
    FILE *cr = do_rnd ? csv_open(ctx, "random.csv",
        "node,win_id,pa,cha_pred,cha_meas,margin_win,margin_runner,localized,mismatch,reps\n") : NULL;
    FILE *cq = do_req ? csv_open(ctx, "requester.csv",
        "node,win_id,pa,cha_s0,cha_s1,cha_dev,m_s0,m_s1,m_dev,same_host,same_dev\n") : NULL;
    FILE *ch = do_req ? csv_open(ctx, "requester_home.csv",
        "node,win_id,pa,home_sock,cha_home_from_s0,cha_home_from_s1,same_home\n") : NULL;

    tally_t T;
    memset(&T, 0, sizeof T);
    g_rng = (uint64_t)g_seed ? (uint64_t)g_seed : 1;

    for (int ni = 0; ni < nnode; ni++) {
        int node = nodes[ni];
        /* node 1 and node 2 (the device HDM) are both homed on package 1; the
         * requester arm's `hsock` is this same value, so an HDM line's home
         * counters are read on socket 1 (design doc 2026-08-22-cha-hash-hi §3.3). */
        int sock = node == 0 ? 0 : 1;
        if (node > 2) { fprintf(stderr, "[chv] node %d: no such node here\n", node); continue; }
        int cpu  = sock == 0 ? g_cpu_s0 : g_cpu_s1;

        memset(g_win, 0, (size_t)WIN_MAX * sizeof *g_win);
        g_nwin = 0;

        plat_buf_t buf;
        say("[chv] node %d: allocating %lld GiB of %s pages ...\n", node, g_gib, g_page);
        if (plat_buf_alloc(&buf, (size_t)g_gib * GIB, node, page) != 0) {
            fprintf(stderr, "[chv] node %d allocation failed -- lower "
                            "--gib-per-node\n", node);
            continue;
        }
        uint64_t total = 0;
        uint64_t dropped = index_windows(&buf, &total);
        say("[chv] node %d: %llu pages in %zu chunk(s) -> %d distinct 1 GiB "
            "windows (%llu pages above the %d-window table, dropped)\n",
            node, (unsigned long long)total, buf.nchunks, g_nwin,
            (unsigned long long)dropped, WIN_MAX);
        char key[32];
        snprintf(key, sizeof key, "n%d_windows", node);
        plat_report_kv_int(ctx->rep, key, g_nwin);

        plat_cpu_pin_and_ramp(cpu);
        int w0 = T.wins_covered;
        if (do_win) arm_windows(cw, node, sock, &T);
        say("[chv] node %d: A1 %d window(s), %d localized, %d NOT localized\n",
            node, T.wins_covered - w0, T.wins_localized, T.wins_unloc);
        if (do_rnd) {
            int r0 = T.rnd_n;
            arm_random(cr, node, sock, &T);
            say("[chv] node %d: A2 %d line(s) predicted-then-measured, "
                "%d mismatch, %d not localized\n",
                node, T.rnd_n - r0, T.rnd_mismatch, T.rnd_unloc);
        }
        if (do_req) {
            int q0 = T.a3_n;
            arm_requester(cq, ch, node, sock, &T);
            say("[chv] node %d: A3 %d line(s) from both sockets: requester CHA "
                "%d agree / %d unlocalized, home CHA %d agree / %d unlocalized\n",
                node, T.a3_n - q0, T.a3_same, T.a3_unloc,
                T.a3_home_same, T.a3_home_unloc);
            plat_cpu_pin_and_ramp(cpu);
        }
        plat_buf_free(&buf);
    }

    if (cw) fclose(cw);
    if (cr) fclose(cr);
    if (cq) fclose(cq);
    if (ch) fclose(ch);

    say("\n== cha_hash_verify summary ==\n");
    say("   A1 windows : %d covered, %d localized, %d unlocalized, %d on CHA>=32\n",
        T.wins_covered, T.wins_localized, T.wins_unloc, T.phantom_win);
    say("   A2 random  : %d lines, %d mismatch, %d unlocalized, %d on CHA>=32\n",
        T.rnd_n, T.rnd_mismatch, T.rnd_unloc, T.rnd_phantom);
    say("   A3 requester: %d lines; requester-side CHA (TOR_INSERTS.IA) %d "
        "agree, %d unlocalized; home CHA (REQUESTS.READS) %d agree, %d "
        "unlocalized\n", T.a3_n, T.a3_same, T.a3_unloc,
        T.a3_home_same, T.a3_home_unloc);
    plat_report_kv_int(ctx->rep, "a1_windows", T.wins_covered);
    plat_report_kv_int(ctx->rep, "a1_localized", T.wins_localized);
    plat_report_kv_int(ctx->rep, "a2_lines", T.rnd_n);
    plat_report_kv_int(ctx->rep, "a2_mismatch", T.rnd_mismatch);
    plat_report_kv_int(ctx->rep, "a2_unlocalized", T.rnd_unloc);
    plat_report_kv_int(ctx->rep, "a3_lines", T.a3_n);
    plat_report_kv_int(ctx->rep, "a3_same", T.a3_same);
    plat_report_kv_int(ctx->rep, "a3_home_same", T.a3_home_same);
    plat_report_kv_int(ctx->rep, "a3_home_unlocalized", T.a3_home_unloc);
    plat_report_kv_int(ctx->rep, "phantom_cha", T.phantom_win + T.rnd_phantom);

    free(g_win);
    free(g_wlist);
    plat_cha_close(g_cha);
    return exp_finish(ctx) || 0;
}
