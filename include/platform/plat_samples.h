/**
 * File: include/platform/plat_samples.h
 * Author: Peichen Guo
 * Description:
 *   L0. The run's sample sink: keeps the DISTRIBUTION every probe measures,
 *   instead of the four or five numbers it happens to print.
 *
 *   WHY THIS EXISTS. Until 2026-08-20 every probe in this repo did the same
 *   thing: fill an array with thousands of per-sample latencies, hand it to
 *   plat_dist_u64() / plat_dist_q_u64(), keep p50/p95/mean/min/max, and
 *   free() the array. 20 000 samples in, five numbers out -- 0.025 %. The
 *   samples never reached disk, so any percentile nobody thought to compute
 *   at run time could only be recovered by RE-RUNNING THE HARDWARE. That is
 *   how a paper figure ended up needing sample-level p25/p75 that no run in
 *   the repo carried. The full account is in
 *   doc/opened_issues/sample_data_discarded.md.
 *
 *   WHERE THE CAPTURE HAPPENS -- and why no probe has to call it.
 *   plat_dist_u64(), plat_dist_q_u64() and plat_dist_dbl() already sort a
 *   COPY of the caller's array. This module hooks that sorted copy, which
 *   means (a) the sparse histogram is one linear pass with no second sort,
 *   and (b) ALL 29 call sites in the repo are covered without editing one of
 *   them. A probe only ever calls plat_samples_label(), and only to make its
 *   own records readable.
 *
 *   WHAT IS STORED BY DEFAULT, AND WHY NOT THE RAW SAMPLES. A sparse
 *   histogram, not the sample array. Root on this box is 100 % full (3.7 GB
 *   free against a 57 GB log/), and dumping raw u64 samples costs ~60 MB for
 *   one home_interference run -- a few runs would fill the disk mid-campaign
 *   and destroy the whole thing. Latency samples cluster hard, so a quantised
 *   histogram is both tiny and near-exact:
 *
 *     unit  = the quantum, chosen so the span holds at most
 *             PLAT_SAMPLES_MAX_BINS non-empty bins (doubled until it fits)
 *     key   = (value - min) / unit
 *     record= min, max, n, unit, then the non-empty (key:count) pairs
 *
 *   Any percentile, and the whole CDF, is recomputable offline to within
 *   `unit`. On a 400 ns span that is 0.1 ns. What it cannot give back is
 *   ORDER; a campaign that needs that pays for the raw dump at the bottom of
 *   this header instead, and pays for it on purpose.
 *
 *   THE TWO GUARDS, BOTH DELIBERATE.
 *     - A byte cap per run. On reaching it the sink STOPS and writes one
 *       loud TRUNCATED line, and plat_samples_dropped() counts what was
 *       lost. The repo forbids silent caps; a truncated file that looks
 *       complete is worse than no file.
 *     - The caller (exp_init) refuses to arm when the filesystem is nearly
 *       full, and records that refusal in the manifest. A probe that cannot
 *       keep its samples must say so, not pretend.
 *
 *   NOT THREAD-SAFE, ONE SINK PER PROCESS. The state is a file-static, like
 *   the CLST monitor's. Probes call the plat_dist_* family from the
 *   measurement thread after the workers have joined; a probe that wants to
 *   summarise from several threads at once must serialise it itself.
 */

#ifndef __PLAT_SAMPLES_H__
#define __PLAT_SAMPLES_H__

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Most non-empty bins one record may hold. The quantum doubles until the
 * data fits this, so it caps the record size (~40 KB of text at worst) and
 * never the accuracy floor: a distribution with few distinct values keeps
 * unit = 1 and is stored EXACTLY. */
#define PLAT_SAMPLES_MAX_BINS   4096u

/* Arm the sink on an already-open stream. @sink is borrowed, not owned: the
 * caller keeps closing it (plat_report_close does, for the exp_* path).
 * @cap_bytes is the per-run budget, 0 meaning "no cap". Returns 0 on success,
 * -1 if @sink is NULL or a sink is already armed. */
int plat_samples_arm(FILE *sink, size_t cap_bytes);

/* Stop capturing and write the trailer. Safe to call when not armed. Does
 * NOT close @sink. */
void plat_samples_disarm(void);

/* 1 while a sink is armed and still inside its byte cap. Probes should not
 * need this; it exists for the manifest. */
int plat_samples_armed(void);

/* Name the records that follow. printf-style, truncated at 200 chars, and
 * it stays in force until the next call -- so a probe sets it once per cell,
 * not once per plat_dist_* call. Records captured before any label carry
 * `label=?`, which is still enough to find them by sequence number. */
void plat_samples_label(const char *fmt, ...);

/* Run totals, for the report and the manifest. `dropped` is the number of
 * records the byte cap refused -- it MUST be reported when non-zero. */
size_t plat_samples_bytes(void);
size_t plat_samples_records(void);
size_t plat_samples_dropped(void);

/* ---- the raw per-sample dump ------------------------------------------
 *
 *   A SECOND, OPTIONAL SINK, AND A DELIBERATELY DIFFERENT TRADE. The sparse
 *   histogram above is the default because it is nearly free and covers all
 *   29 call sites without touching one of them. It throws away exactly one
 *   thing: ORDER. A histogram cannot answer "did the victim get slower over
 *   the window", "are the slow samples bunched", or "is the tail one burst or
 *   a steady drip" -- and those are drift questions, which is the class the
 *   `by block decile` line in home_interf_probe's raw log was invented to
 *   half-answer.
 *
 *   So when a campaign is worth the disk, a probe can also hand its sample
 *   vector here IN THE ORDER IT WAS MEASURED, and it lands as one binary file
 *   under a directory of its own (exp_init points that at
 *   <out-dir>/raw_datadir/). Unlike the histogram this is NOT automatic: the
 *   sorted copy plat_stats.c owns has already lost the order, so only the
 *   probe that still holds the original array can do it.
 *
 *   WHY 32 BITS BY DEFAULT. The values are TSC ticks for one sample; a
 *   512-hop chase at LLC latency is ~26 000 ticks, five orders below
 *   UINT32_MAX. Storing 4 bytes instead of 8 halves a campaign's cost --
 *   ~3 MB per host_bw_lat run rather than 6. A vector that does not fit is
 *   widened to 8 bytes WHOLE and says `width=8` in the index; nothing is ever
 *   wrapped, because a wrapped tick reads as a fast sample and would be
 *   invisible.
 *
 *   TWO DIRECTORIES, ONE LETTER APART, AND THEY HOLD DIFFERENT THINGS.
 *   plat_report already splits a run's artifacts three ways: `raw/` is the
 *   reviewable per-cell logs, `raw_data/` is the bulk that scales with the
 *   sample count -- which is where the HISTOGRAM sink above writes its
 *   samples.txt -- and this module's raw dump gets a third, `raw_datadir/`,
 *   because it is binary rather than text and one file per vector rather than
 *   one file per run. Both bulk directories are in .gitignore; neither may
 *   ever hold something a reviewer is expected to read.
 *
 *   THE LAYOUT.  <dir>/index.txt is the head-able part, one line per vector:
 *
 *     V seq=0 name=cell0.t.rep0.co_run n=22314 width=4 min=1699 max=48221 label=<to eol>
 *
 *   and <dir>/<name>.u32 (or .u64) holds n little-endian values, nothing
 *   else. numpy.fromfile(path, dtype="<u4") is the whole reader.
 *
 *   SAME TWO GUARDS as the histogram, and for the same reason: a byte cap
 *   that announces itself in index.txt and counts what it refused, and a
 *   caller that declines to arm when the filesystem is nearly full. */

/* Arm the raw dump into @dir, creating it if needed. @cap_bytes is the
 * per-run budget, 0 meaning "no cap". Returns 0 on success, -1 if @dir is
 * NULL, cannot be created, or a raw sink is already armed. */
int plat_samples_raw_arm(const char *dir, size_t cap_bytes);

/* Write the index trailer and stop capturing. Safe when not armed. */
void plat_samples_raw_disarm(void);

/* 1 while the raw sink is armed and still inside its byte cap. */
int plat_samples_raw_armed(void);

/* Store @v's @n values in the given order under @name. @name must be a bare
 * file-name stem -- no '/', no dot names -- and the caller's array is not
 * modified. Returns 0 on success, -1 when not armed, capped, or the write
 * fails. The current plat_samples_label() is recorded on the index line. */
int plat_samples_raw_u64(const char *name, const uint64_t *v, size_t n);

/* The 32-bit sibling: same file, same index line, values always stored 4 bytes
 * wide. Exists so a big ARRAY OF COUNTS -- a probe's per-ns histogram -- can be
 * written without widening it into a temporary first. Same return codes. */
int plat_samples_raw_u32(const char *name, const uint32_t *v, size_t n);

/* Run totals for the report and the manifest. `dropped` is the number of
 * vectors the byte cap refused; it MUST be reported when non-zero. */
size_t plat_samples_raw_bytes(void);
size_t plat_samples_raw_files(void);
size_t plat_samples_raw_dropped(void);

/* The capture entry points. Called by plat_stats.c with its own sorted copy;
 * no experiment should call these directly. @sorted must be ascending -- the
 * histogram pass relies on it and does not check. */
void plat_samples_capture_u64(const uint64_t *sorted, size_t n,
                              const char *src);
void plat_samples_capture_dbl(const double *sorted, size_t n,
                              const char *src);

#endif /* __PLAT_SAMPLES_H__ */
