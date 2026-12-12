/* tl_fifo.c — the unbounded one-in-one-out FIFO of ds
 * 2026-09-08-track-less-trace-sim s3.7.  One enqueue and one dequeue per port
 * interval; service is pipelined, so a long service latency never slows the
 * dequeue port.  Admission is closed-form (three ticks per request), so no
 * per-cycle events are needed; occupancy is integrated lazily by walking the
 * ring of records that have not yet passed both ports.
 *
 * Everything the model reads back -- queue depth, queue wait, backlog -- counts
 * the requests that are still waiting IN FRONT of the enqueue port too
 * (ds s3.7: they must not vanish from the resource ledger just because they are
 * not enqueued yet).
 *
 * ENQUEUE EDGE.  enq = tl_ceil_to_cycle(arrival), verbatim from ds s3.7, and
 * tl_ceil_to_cycle() is the identity on a cycle boundary (tl_tick.c, pinned by
 * the Task-1 test: ceil(0) == 0, ceil(1024) == 1024).  An arrival that lands on
 * a boundary therefore enqueues at its own tick and dequeues one cycle later.
 * The alternative rule -- floor(arrival / P) * P + P, "the port fires at the end
 * of the cycle the request arrived in" -- is what ds s3.7 forbids when it says
 * the first request computes from its own terms, "避免人为增加首请求的空 cycle".
 * The difference is not a t=0 curiosity: one module's arrival tick is the
 * previous module's completion tick, and cycle-derived service latencies put
 * those on boundaries constantly, so the wrong rule would add one uncore cycle
 * per hop and one extra entry-cycle of queue depth per request.
 */
#include <stdlib.h>
#include <string.h>
#include "tl_fifo.h"
#include "tl_tick.h"

#define TL_FIFO_RING_MIN 64u

/* records still in the ring: everything admitted that has not passed dequeue */
static size_t ring_size(const tl_fifo_t *f)
{
    return (size_t)(f->arrivals - f->dequeues);
}

static tl_fifo_rec_t *rec_at(const tl_fifo_t *f, size_t off)
{
    return &f->ring[(f->head + off) % f->cap];
}

static void ring_push(tl_fifo_t *f, tl_fifo_rec_t r)
{
    size_t size = ring_size(f);
    if (size >= f->cap) {                       /* >= : also the cap == 0 case */
        size_t ncap = f->cap ? f->cap * 2 : TL_FIFO_RING_MIN;
        tl_fifo_rec_t *nr = (tl_fifo_rec_t *)malloc(ncap * sizeof(*nr));
        if (!nr) abort();                       /* offline model: no recovery */
        for (size_t i = 0; i < size; i++) nr[i] = *rec_at(f, i);
        free(f->ring);
        f->ring = nr; f->cap = ncap; f->head = 0; f->tail = size;
    }
    f->ring[f->tail] = r;
    f->tail = (f->tail + 1) % f->cap;
}

/* Apply every port event whose tick is <= f->last_t, then drop the records
 * that have passed both ports.  Both cursors are offsets from head. */
static void cross_events(tl_fifo_t *f)
{
    size_t size = ring_size(f);
    while (f->c_enq < size && rec_at(f, f->c_enq)->enq <= f->last_t) {
        f->enqueues++; f->c_enq++;
    }
    while (f->c_deq < size && rec_at(f, f->c_deq)->deq <= f->last_t) {
        f->dequeues++; f->inflight++; f->c_deq++;
    }
    if (f->c_deq) {
        /* deq >= enq for every record, so c_enq >= c_deq here */
        f->head  = (f->head + f->c_deq) % f->cap;
        f->c_enq -= f->c_deq;
        f->c_deq  = 0;
    }
}

void tl_fifo_init(tl_fifo_t *f, const char *id, tl_tick_t enq_iv, tl_tick_t deq_iv)
{
    memset(f, 0, sizeof(*f));
    if (id) { strncpy(f->id, id, sizeof(f->id) - 1); f->id[sizeof(f->id) - 1] = '\0'; }
    f->enq_iv = enq_iv ? enq_iv : TL_TICKS_PER_CYCLE;
    f->deq_iv = deq_iv ? deq_iv : TL_TICKS_PER_CYCLE;
}

void tl_fifo_free(tl_fifo_t *f)
{
    free(f->ring);
    f->ring = NULL; f->cap = f->head = f->tail = 0;
    /* The counters survive free() on purpose: the teardown report reads them
     * after the ring is gone.  They also mean a freed FIFO is NOT re-usable --
     * ring_size() would still claim the dropped records -- so a freed FIFO must
     * go through tl_fifo_init() again before the next admit. */
    f->c_enq = f->c_deq = 0;
}

/* now == f->last_t is NOT a no-op: a port event that sits exactly on last_t
 * (an arrival on a cycle boundary enqueues at its own tick) has to be crossed
 * before the caller reads pending_enqueue / depth back.  Only now < last_t,
 * which the header forbids, is ignored. */
void tl_fifo_advance(tl_fifo_t *f, tl_tick_t now)
{
    if (now < f->last_t) return;
    for (;;) {
        size_t size = ring_size(f);
        tl_tick_t next = now;
        if (f->c_enq < size && rec_at(f, f->c_enq)->enq < next) next = rec_at(f, f->c_enq)->enq;
        if (f->c_deq < size && rec_at(f, f->c_deq)->deq < next) next = rec_at(f, f->c_deq)->deq;
        tl_tick_t dt = next - f->last_t;
        if (dt) {
            f->area_depth    += (unsigned __int128)tl_fifo_depth_now(f) * dt;
            f->area_inflight += (unsigned __int128)f->inflight * dt;
        }
        f->last_t = next;
        cross_events(f);
        if (next == now) return;
    }
}

void tl_fifo_admit(tl_fifo_t *f, tl_tick_t arrival, tl_tick_t service,
                   tl_tick_t *enq, tl_tick_t *deq, tl_tick_t *complete)
{
    tl_fifo_advance(f, arrival);

    tl_tick_t e = tl_ceil_to_cycle(arrival);      /* ds s3.7, identity on a boundary */
    if (f->n) { tl_tick_t t = f->last_enq + f->enq_iv; if (t > e) e = t; }
    tl_tick_t d = e + TL_TICKS_PER_CYCLE;
    if (f->n) { tl_tick_t t = f->last_deq + f->deq_iv; if (t > d) d = t; }

    f->last_enq = e; f->last_deq = d; f->n++;
    f->sum_enq_wait  += (unsigned __int128)(e - arrival);
    f->sum_fifo_wait += (unsigned __int128)(d - e);

    tl_fifo_rec_t r = { arrival, e, d };
    ring_push(f, r);              /* sizes the ring from the OLD arrival count */
    f->arrivals++;

    uint64_t depth = tl_fifo_depth_now(f);
    if (depth > f->peak_depth) f->peak_depth = depth;

    *enq = e; *deq = d; *complete = d + service;
}

void tl_fifo_note_complete(tl_fifo_t *f, tl_tick_t now)
{
    tl_fifo_advance(f, now);
    /* The plan sketch says "inflight--".  The clamp is deliberate: an engine
     * bug that completes a request twice would otherwise wrap inflight to
     * 2^64-1 and poison area_inflight for the rest of the run.  Clamped, the
     * damage stays visible and bounded -- completions > dequeues is the
     * signature the caller can check. */
    if (f->inflight) f->inflight--;
    f->completions++;
}

uint64_t tl_fifo_depth_now(const tl_fifo_t *f)
{
    return f->arrivals - f->dequeues;            /* pending_enqueue + fifo_depth */
}

uint64_t tl_fifo_pending_enqueue_now(const tl_fifo_t *f)
{
    return f->arrivals - f->enqueues;
}
