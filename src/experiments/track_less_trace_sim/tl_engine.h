/* tl_engine.h — the event loop.  ISSUE walks the trace on the fixed schedule
 * of ds s2.1 without waiting for completions; each access becomes zero, one or
 * more transactions; each transaction walks its flow's node list; DRAIN runs
 * until the heap is empty.  Two windows are snapshotted: `issue` at the
 * scheduled end of the trace, `issue_drain` when nothing is left in flight. */
#ifndef TL_ENGINE_H
#define TL_ENGINE_H
#include "tl_types.h"
#include "tl_trace.h"
#include "tl_profile.h"
#include "tl_addr.h"
#include "tl_host.h"
#include "tl_dcache.h"
#include "tl_predictor.h"
#include "tl_flows.h"
#include "tl_heap.h"
#include "tl_stats.h"

typedef struct tl_cfg {
    tl_policy_t policy; tl_sock_t home;
    uint64_t device_cache_bytes; uint32_t device_ways;
    uint64_t rate_num, rate_den;             /* accesses/s = num/den */
    int issue_clock_instruction;             /* 0 = memory_access (main line), 1 = instruction */
    uint64_t predictor_entries, promotion_threshold, counter_max, predictor_seed;
    tl_tick_t predictor_epoch_ticks;
    uint64_t max_events_live, max_txns_live; /* operation caps -> incomplete (ds s9) */
    int nc_push;                             /* write policy sensitivity: ItoMWr instead of WOWrInv* */
    uint64_t events_sample;                  /* every n-th NODE_DONE into raw/events_sample.csv; 0 = off */
} tl_cfg_t;

typedef struct tl_engine tl_engine_t;

tl_engine_t *tl_engine_new(const tl_cfg_t *cfg, const tl_profile_t *prof, tl_addr_map_t *addr, tl_stats_t *st);
void         tl_engine_free(tl_engine_t *e);
/* ISSUE the whole trace on the fixed schedule, then DRAIN.  Returns 0 complete,
 * 1 incomplete (cap hit; stats carry the partial window), -1 error. */
int  tl_engine_run(tl_engine_t *e, tl_trace_src_t *src);
tl_tick_t tl_engine_t_issue_end(const tl_engine_t *e);
tl_tick_t tl_engine_t_drain_end(const tl_engine_t *e);
/* gate 4/5/6 self-checks after DRAIN: issued==completed, every generation dead
 * or resident-and-ready, every FIFO drained, TOR live == 0.  0 = pass. */
int  tl_engine_selfcheck(const tl_engine_t *e, char *why, size_t cap);
/* Print every transaction still in flight, with what it is waiting on.  A
 * run that ends with anything left is a modelling bug, and "N left" is not a
 * diagnosis -- this is what report.txt carries instead. */
void tl_engine_dump_stuck(const tl_engine_t *e, FILE *out);
uint64_t tl_engine_peak_events(const tl_engine_t *e);
uint64_t tl_engine_peak_txns(const tl_engine_t *e);
tl_host_t *tl_engine_host(tl_engine_t *e);
void tl_engine_set_events_csv(tl_engine_t *e, FILE *f);
/* test accessors */
tl_dstate_t tl_engine_dcache_state(const tl_engine_t *e, uint64_t line);          /* TL_DST_I when absent */
tl_tick_t   tl_engine_txn_first_tick(const tl_engine_t *e, tl_opcode_t opc);      /* UINT64_MAX if none */
#endif
