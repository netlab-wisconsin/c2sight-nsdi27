/* tl_host.h — ds s3.2.1 / s3.7 / s3.8.  One tl_cha_t per (socket, CHA): the
 * finite SF, the metadata-only LLC, the TOR ledger per class, and one
 * tl_fifo_t per queue_group the profile declares.  Directory entries are
 * unbounded (hash by line).  NOTHING here schedules: the engine owns time.
 *
 * The SF is the one structure in this model that is FINITE.  A full set does
 * not silently drop a tag: it picks a victim, marks the way `evicting` and
 * reserves it for the requester, and the way becomes reusable only after the
 * recall's tl_sf_remove.  A request that arrives while every way of its set is
 * locked parks in that set's unbounded pending queue, in FIFO order. */
#ifndef TL_HOST_H
#define TL_HOST_H
#include "tl_types.h"
#include "tl_fifo.h"
#include "tl_profile.h"
#include "tl_addr.h"

/* host_device_queueing_effect.md: the device's D2H lands on PRQ_NON_IOSF, a
 * far home's inbound on RRQ, an inbound snoop on IPQ. */
typedef enum { TL_TOR_PRQ = 0, TL_TOR_RRQ, TL_TOR_IPQ, TL_TORCLASS_N } tl_torclass_t;
extern const char *const tl_torclass_name[TL_TORCLASS_N];

typedef struct {
    uint8_t valid, evicting, reserved;   /* evicting: still LIVE (ds); reserved: held for reserved_for */
    uint64_t line; tl_sfstate_t state; uint64_t reserved_for; uint64_t stamp;
} tl_sf_way_t;

typedef struct { uint64_t *ids; size_t n, cap, head; } tl_idq_t;   /* FIFO of txn ids parked on one set */

typedef struct {
    uint64_t live, peak_live, reserved, peak_reserved;
    unsigned __int128 area_live, area_reserved;
    uint64_t inserts, removes, updates, lookups, evictions_started, way_waits;
    uint64_t pending_peak;              /* max parked allocations over all sets */
} tl_sf_stats_t;

/* Residency histogram, plan D12: 2048 bins of 2^(1/8) in the TICK domain, the
 * same scale the access-latency histogram uses.  A log2 bin would put p95 on
 * the next power of two, i.e. up to 2x the true value. */
#define TL_RES_BINS 2048
int tl_res_bin(tl_tick_t ticks);
double tl_res_bin_upper_ticks(int bin);

typedef struct {
    uint64_t live, peak, allocs, frees; unsigned __int128 area, sum_residency;
    uint64_t res_hist[TL_RES_BINS];
} tl_tor_stats_t;

typedef struct { uint8_t valid, dirty; uint64_t line, stamp; } tl_llc_way_t;

typedef struct {
    tl_sock_t sock; int id;
    /* SF */
    uint32_t sf_sets, sf_ways; tl_sf_way_t *sf; tl_idq_t *sf_pending;
    int sf_policy;                      /* 0 lru (main line, D14), 1 random (sensitivity arm) */
    uint64_t sf_rng;
    tl_sf_stats_t sfs;
    uint64_t sf_pending_live;
    /* LLC metadata */
    uint32_t llc_sets, llc_ways; tl_llc_way_t *llc;
    uint64_t llc_lookups, llc_hits, llc_deposits, llc_dirty_evictions, llc_removes, llc_live;
    uint64_t rsf_lookups, rsf_inserts, rsf_removes;   /* D9: counts only, no capacity model in v1 */
    /* TOR */
    tl_tor_stats_t tor[TL_TORCLASS_N];
    /* module FIFOs of this CHA: one per queue_group the profile names with instance cha* */
    tl_fifo_t *fifo; char (*fifo_group)[32]; int n_fifo;
    tl_tick_t last_t; uint64_t stamp_clock;
} tl_cha_t;

typedef struct { tl_fifo_t rd, wr; int shared; tl_sock_t sock; int id; tl_tick_t last_t; } tl_imc_t;

typedef struct {
    const tl_profile_t *prof; const tl_addr_map_t *addr;
    int n_cha[TL_SOCK_N], n_imc[TL_SOCK_N];
    tl_cha_t *cha[TL_SOCK_N]; tl_imc_t *imc[TL_SOCK_N];
    /* directory: line -> state, unbounded (ds s3.2.1) */
    uint64_t *dir_key; uint8_t *dir_val; uint8_t *dir_used;
    size_t dir_cap, dir_n; uint64_t dir_updates;
    /* directory LOOKUPS are counted by the flow's A_DIR_LOOKUP action, not
     * here: tl_dir_get is also called by the engine's own bookkeeping, and
     * counting there would book reads the model never made. */
    int dir_update_on_device_fill, dir_clear_on_clean_evict;
    tl_tick_t last_t;
} tl_host_t;

int  tl_host_init(tl_host_t *h, const tl_profile_t *p, const tl_addr_map_t *a);
void tl_host_free(tl_host_t *h);
tl_cha_t *tl_host_cha(tl_host_t *h, tl_sock_t s, int id);
tl_imc_t *tl_host_imc(tl_host_t *h, tl_sock_t s, int id);
tl_fifo_t *tl_cha_fifo(tl_cha_t *c, const char *queue_group);            /* NULL if the profile has no such group */
tl_fifo_t *tl_imc_fifo(tl_imc_t *m, const char *module_id);              /* "imc_read" / "imc_write" */
void tl_host_advance(tl_host_t *h, tl_tick_t now);                        /* every FIFO + every integral */

/* --- SF (ds s3.2.1): finite; a full set picks a victim and RECALLS it --- */
typedef enum { TL_SFA_OK = 0, TL_SFA_RECALL = 1, TL_SFA_WAIT = 2 } tl_sfa_rc_t;
/* Try to allocate for txn @txn_id.  OK: entry is live now.  RECALL: *victim_line
 * is the way's current holder; the way is marked evicting + reserved_for txn;
 * the caller spawns the recall flow and parks.  WAIT: every way is evicting or
 * reserved for someone else; txn is appended to the set's pending queue. */
tl_sfa_rc_t tl_sf_alloc(tl_cha_t *c, uint64_t line, tl_sfstate_t st, uint64_t txn_id, tl_tick_t now, uint64_t *victim_line);
int  tl_sf_lookup(tl_cha_t *c, uint64_t line, tl_sfstate_t *st);          /* 1 hit; counts sfs.lookups */
int  tl_sf_update(tl_cha_t *c, uint64_t line, tl_sfstate_t st);           /* 1 ok; counts sfs.updates */
/* Remove @line (recall or device eviction finished).  The way stays reserved
 * for reserved_for if set.  Returns the txn id waiting for this way (0 if none). */
uint64_t tl_sf_remove(tl_cha_t *c, uint64_t line, tl_tick_t now);
/* Pop the next parked txn of the set holding @line (0 if none): the engine
 * re-runs tl_sf_alloc for it after a way came free. */
/* Give back every way this transaction had reserved in @line's set, for a
 * transaction that will never allocate (its generation was superseded).  An
 * unclaimed reservation locks the way for the rest of the run.  Returns how
 * many were released. */
int      tl_sf_release_reservation(tl_cha_t *c, uint64_t line, uint64_t txn_id);
uint64_t tl_sf_pending_pop(tl_cha_t *c, uint64_t line);
uint32_t tl_sf_set_of(const tl_cha_t *c, uint64_t line);
/* ds s5.3 gate 6, per SET: a set may never hold two entries for one line,
 * and live + reserved may never exceed its ways. */
int      tl_sf_set_duplicate(const tl_cha_t *c, uint32_t set_idx);
uint32_t tl_sf_set_live(const tl_cha_t *c, uint32_t set_idx);

/* --- LLC metadata (ds s3.2): decides the data source, and whether a deposit
 *     evicts a dirty line (which is what turns into an iMC write) --- */
int  tl_llc_lookup(tl_cha_t *c, uint64_t line, int *dirty);                                   /* 1 hit */
int  tl_llc_deposit(tl_cha_t *c, uint64_t line, int dirty, uint64_t *victim_line, int *victim_dirty);  /* 1 if a victim was evicted */
int  tl_llc_remove(tl_cha_t *c, uint64_t line);
/* --- directory --- */
tl_dirstate_t tl_dir_get(tl_host_t *h, uint64_t line);
void          tl_dir_set(tl_host_t *h, uint64_t line, tl_dirstate_t st);
/* --- TOR ledger (ds s3.8): alloc/free are explicit flow nodes --- */
void tl_tor_alloc(tl_cha_t *c, tl_torclass_t k, tl_tick_t now);
void tl_tor_free (tl_cha_t *c, tl_torclass_t k, tl_tick_t alloc_tick, tl_tick_t now);
#endif
