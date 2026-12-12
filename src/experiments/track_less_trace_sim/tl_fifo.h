/* tl_fifo.h — ds s3.7 verbatim:
 *   enqueue_i  = max(ceil_to_cycle(arrival_i), enqueue_(i-1) + enq_iv)   (2nd request on)
 *   dequeue_i  = max(enqueue_i + P,            dequeue_(i-1) + deq_iv)   (2nd request on)
 *   complete_i = dequeue_i + service_latency_i
 * The first request uses only its own terms.  Admission order IS FIFO order:
 * the engine calls tl_fifo_admit in heap order, i.e. by (arrival, seq).
 * ceil_to_cycle is tl_ceil_to_cycle() and is the IDENTITY on a cycle boundary,
 * so an arrival that lands on an edge enqueues at its own tick and dequeues one
 * cycle later; it must not be re-derived as floor(arrival / P) * P + P.
 * A delay_only module has NO tl_fifo_t (ds s3.6) -- see tl_profile. */
#ifndef TL_FIFO_H
#define TL_FIFO_H
#include "tl_types.h"

typedef struct { tl_tick_t arr, enq, deq; } tl_fifo_rec_t;

typedef struct {
    char      id[48];
    tl_tick_t enq_iv, deq_iv;          /* ticks; default TL_TICKS_PER_CYCLE */
    uint64_t  n;                        /* admitted so far */
    tl_tick_t last_enq, last_deq;
    /* monotone ring of (arr, enq, deq) not yet fully passed; heads = cursors */
    tl_fifo_rec_t *ring; size_t cap, head, tail;
    size_t c_enq, c_deq;                /* first record whose enq / deq > last_t (indices into ring order) */
    /* counters (ds s5.1 FIFO row) */
    uint64_t arrivals, enqueues, dequeues, completions;
    uint64_t inflight;                  /* dequeued, not yet completed */
    uint64_t peak_depth;                /* max(pending_enqueue + fifo_depth) */
    tl_tick_t last_t;                   /* integrals are exact up to here */
    unsigned __int128 area_depth;       /* entry*tick of (pending + fifo) */
    unsigned __int128 area_inflight;    /* entry*tick of service in-flight */
    unsigned __int128 sum_enq_wait;     /* sum(enq - arr) */
    unsigned __int128 sum_fifo_wait;    /* sum(deq - enq) */
} tl_fifo_t;

void tl_fifo_init(tl_fifo_t *f, const char *id, tl_tick_t enq_iv, tl_tick_t deq_iv);
void tl_fifo_free(tl_fifo_t *f);
/* Admit one request arriving at @arrival (must be >= f->last_t).  Writes the
 * three ticks; advances the integrals to @arrival first. */
void tl_fifo_admit(tl_fifo_t *f, tl_tick_t arrival, tl_tick_t service,
                   tl_tick_t *enq, tl_tick_t *deq, tl_tick_t *complete);
/* Integrate occupancy up to @now (>= last_t).  Cheap: walks the ring cursors. */
void tl_fifo_advance(tl_fifo_t *f, tl_tick_t now);
/* The engine calls this when a request's complete event fires. */
void tl_fifo_note_complete(tl_fifo_t *f, tl_tick_t now);
/* pending_enqueue + fifo_depth at last_t (call advance first). */
uint64_t tl_fifo_depth_now(const tl_fifo_t *f);
uint64_t tl_fifo_pending_enqueue_now(const tl_fifo_t *f);
#endif
