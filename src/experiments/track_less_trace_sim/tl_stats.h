/* tl_stats.h — every ds s5.1 metric, two windows, long-form result.csv (ds s7.3).
 *
 * Two sources feed it, and they are kept apart on purpose:
 *   - the HOST already counts what it does (SF operations, LLC, RSF, directory
 *     updates, TOR allocs/frees and every FIFO), so a snapshot reads those
 *     straight off tl_host_t.  Nothing re-counts them, which is how a cache
 *     hit can never be booked as an SF lookup (ds s5.3 gate 6).
 *   - the ENGINE counts what only it knows (accesses, hits, transactions per
 *     opcode, directory lookups, iMC operations by cause) through
 *     tl_stats_inc().
 *
 * A snapshot turns the current state into result.csv ROWS for that window.
 * Counters are absolute at the snapshot instant; integrals are read from the
 * host after tl_host_advance(), so an entry still resident at the window edge
 * is truncated there and also reported as `.end` (ds s5.1). */
#ifndef TL_STATS_H
#define TL_STATS_H
#include "tl_types.h"
#include "tl_profile.h"
#include "tl_host.h"
#include "platform/plat_report.h"

typedef enum { TL_WIN_ISSUE = 0, TL_WIN_ISSUE_DRAIN = 1, TL_WIN_N } tl_win_t;
extern const char *const tl_win_name[TL_WIN_N];

struct tl_cfg;
typedef struct tl_stats tl_stats_t;

tl_stats_t *tl_stats_new(const tl_profile_t *p, const struct tl_cfg *cfg);
void        tl_stats_free(tl_stats_t *s);
void        tl_stats_bind_host(tl_stats_t *s, tl_host_t *h);

/* One engine counter.  @sock may be TL_SOCK_N for "not per socket"; @instance
 * < 0 and @txn_class NULL mean "not per instance / class". */
void tl_stats_inc(tl_stats_t *s, const char *metric, tl_sock_t sock, int instance,
                  const char *txn_class, uint64_t by);

/* Access latency (ds s5.2).  An access is issued once and completes when its
 * LAST line sub-access completes; @how is "ready_hit" | "pending_hit" | "miss"
 * and the access is classified by its worst sub. */
void tl_stats_access_issued(tl_stats_t *s, uint64_t access_seq, uint32_t n_sub, tl_op_t op, tl_tick_t t_issue);
void tl_stats_access_sub_done(tl_stats_t *s, uint64_t access_seq, uint32_t sub_seq, tl_tick_t now, const char *how);

/* Freeze this window: advance the host to @now, then emit its rows. */
void tl_stats_snapshot(tl_stats_t *s, tl_win_t w, tl_tick_t now);
void tl_stats_note_unfinished(tl_stats_t *s, tl_win_t w, uint64_t accesses, uint64_t txns);
/* Mark every output that depends on an `unknown` latency invalid (ds s3.9). */
void tl_stats_note_unknown_latency(tl_stats_t *s, const char *module_id);

int  tl_stats_write(tl_stats_t *s, plat_report_t *rep, const char *run_id,
                    const char *workload_id, const char *roi_id);
int  tl_stats_write_gates(tl_stats_t *s, plat_report_t *rep, int engine_complete,
                          const char *selfcheck_why);
/* Gate 1 (trace integrity) is the loader's verdict, not the engine's: the
 * caller sets it from tl_trace_verify_dir before tl_stats_write_gates.  A
 * synthetic trace leaves it unset, and the writer emits null. */
void tl_stats_set_trace_gate(tl_stats_t *s, int pass, const char *detail);
int  tl_stats_write_module_counters(tl_stats_t *s, plat_report_t *rep);

/* --- test accessors (cycles = ticks / 1024, doubles) --- */
/* @metric without a suffix means ".count"; the value is the window's aggregate
 * row (every socket, every instance, every class). */
uint64_t  tl_stats_count(const tl_stats_t *s, tl_win_t w, const char *metric);
double    tl_stats_access_mean_cycles(const tl_stats_t *s, int op);   /* TL_OP_R / TL_OP_W / 2 = all */
uint64_t  tl_stats_access_n(const tl_stats_t *s, int op);
double    tl_stats_tor_mean_cycles(const tl_stats_t *s, tl_sock_t sock, tl_torclass_t k);
uint64_t  tl_stats_sf_end_live(const tl_stats_t *s, tl_sock_t sock);
/* UINT64_MAX if not complete; the last 1<<16 accesses only -- tests, not results. */
tl_tick_t tl_stats_access_complete_tick(const tl_stats_t *s, uint64_t access_seq);
#endif
