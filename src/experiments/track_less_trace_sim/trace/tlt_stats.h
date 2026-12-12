/* tlt_stats.h -- the reading half of tlt_trace_tool: gate checks (G-T1, G-T5,
 * G-T6), the selection statistics of section 0.5, and the CSV export.
 *
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 6.
 *
 * Everything here takes a TRACE DIRECTORY, not a file, because a trace is
 * three files that have to agree: trace.tlt.zst (the records), pcs.csv (the
 * static instruction table) and plugin_counts.kv (what the plugin thought it
 * wrote).  G-T1 is exactly that agreement. */
#ifndef TLT_STATS_H
#define TLT_STATS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "tlt_format.h"

#define TLT_TRACE_FILE  "trace.tlt.zst"
#define TLT_PCS_FILE    "pcs.csv"
#define TLT_COUNTS_FILE "plugin_counts.kv"

/* --- plugin_counts.kv ---------------------------------------------------- */

struct tlt_kv { char key[64]; char val[64]; };

/* Reads "key=value" lines; blank lines and lines starting with '#' are
 * skipped.  Allocates *out (free() it) and stores the line count in *n.
 * Returns 0, or <0 if the file cannot be read. */
int tlt_kv_load(const char *path, struct tlt_kv **out, size_t *n);
/* A repeated key keeps the LAST value: the plugin writes each key once, and a
 * later append is an override.  Returns 0 found, -1 missing, -2 unparseable. */
int tlt_kv_u64(const struct tlt_kv *kv, size_t n, const char *key, uint64_t *out);
/* NULL when the key is absent; the pointer is into @kv, not a copy. */
const char *tlt_kv_str(const struct tlt_kv *kv, size_t n, const char *key);

/* --- verify (gates G-T1, G-T5, G-T6) -------------------------------------- */

struct tlt_verify {
    uint64_t kind_cnt[TLT_K_N];
    uint64_t records, fnv, first_seq, last_seq, pc_rows;
    unsigned max_size_log2;
    int  rc;
    char why[256];        /* the FIRST failure, empty when rc == 0 */
    /* Which gate the failure belongs to.  verify checks three of the six, and
     * without this every one of them reports as G-T1 -- so a trace rejected
     * for a 32 B access would be recorded in the manifest as an integrity
     * failure, sending the reader after the wrong thing. */
    char gate[8];         /* "G-T1" | "G-T5" | "G-T6"; empty when rc == 0 */
};

/* 0 = G-T1 + G-T5 + G-T6 all pass; <0 = failed, with the reason in v->why. */
int tlt_verify_run(const char *dir, struct tlt_verify *v);

/* --- stat (section 0.5) --------------------------------------------------- */

#define TLT_REUSE_BUCKETS 41
#define TLT_REUSE_COLD    40      /* first touch of a line; never an aliased distance */
#define TLT_MAX_PAIRS     64

struct tlt_stats {
    uint64_t records_mem, instructions_in_roi, op_r, op_w;
    uint64_t line_accesses, cross_line_accesses;
    uint64_t unique_lines_64b, unique_pages_4k, lines_touched_once;
    uint64_t size_hist[8];                       /* indexed by size_log2, 1..128 B */
    uint64_t reuse_hist[TLT_REUSE_BUCKETS];      /* LRU stack distance in distinct lines */
    uint64_t reuse_hist_w[TLT_REUSE_BUCKETS];    /* the write accesses only */
    unsigned max_size_log2;
    size_t   n_pairs;
    int      pairs_truncated;                    /* more than TLT_MAX_PAIRS marker pairs */
    /* MEM records seen between an inner ROI_END and the next ROI_BEGIN.  Those
     * accesses are inside the recorded region (section 0.7) but belong to no
     * marker pair, so charging them to the preceding pair would overstate it.
     * They are counted globally and reported here instead. */
    uint64_t gap_mem;
    /* FNV-1a over what a replay actually consumes: for each record, the
     * cache-line-relevant fields plus the RESOLVED pc, in order.
     *
     * Two things are deliberately excluded, because both move between two
     * captures of the same workload while the replay does not:
     *   - the absolute instruction_seq carried in the `addr` of ESCAPE /
     *     ROI_BEGIN / ROI_END.  A workload doing wall-clock-dependent work
     *     before its ROI (STREAM spins in checktick() until the clock ticks)
     *     lands the ROI at a different instruction number every run.
     *   - `pc_id`, which is assigned in first-TRANSLATION order.  The same run
     *     with a different pre-ROI path renumbers every id, so the pc SET is
     *     identical while every meta word differs.  The pc it resolves to is
     *     hashed instead, which is also what the model's loader consumes.
     * payload_fnv1a64 and trace_sha256 cover the file exactly as written and
     * are sensitive to both; this digest is the one that has to be stable for
     * two captures to replay identically. */
    uint64_t content_fnv;
    struct { uint64_t mem, unique_lines, op_w; } pair[TLT_MAX_PAIRS];
};

/* Two passes over the trace: one to count line accesses (the Fenwick tree
 * needs the length up front), one to measure.  The reuse distance is exact
 * (Bennett-Kruskal, O(n log n)), never sampled.  Returns 0, <0 on a read
 * error. */
int  tlt_stats_run(const char *dir, struct tlt_stats *s);
/* Section 0.5's keys, derived ratios included.  rw_ratio is null when there
 * are no writes; the other ratios are 0 when their denominator is 0. */
void tlt_stats_json(const struct tlt_stats *s, FILE *f);

/* --- dump ----------------------------------------------------------------- */

/* One CSV row per record; with @split, one row per 64 B sub-access instead
 * (non-MEM records still get one row, with the sub columns empty).  @limit 0
 * means every record.  @roi_relative counts instruction_seq from the first
 * ROI_BEGIN.  Returns 0, <0 on a read error. */
int  tlt_dump(const char *dir, FILE *f, uint64_t limit, int split, int roi_relative);

#endif /* TLT_STATS_H */
