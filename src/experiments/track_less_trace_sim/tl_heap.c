/* tl_heap.c — the simulator's one event queue: an array binary min-heap
 * ordered by the ds s3.7 key (tick, event_priority, event_seq).
 *
 * The seq field is what makes a replay deterministic: two events that land on
 * the same tick with the same priority come back out in push order, so the
 * result never depends on heap internals. seq is global and starts at 1, which
 * leaves 0 free as "no event".
 */
#include <stdio.h>
#include <stdlib.h>
#include "tl_heap.h"

struct tl_heap {
    tl_ev_t *a;
    size_t   n;
    size_t   cap;
    uint64_t seq;     /* last seq handed out */
    uint64_t peak;    /* high-water mark of n, for the manifest */
};

static int less(const tl_ev_t *x, const tl_ev_t *y)
{
    if (x->tick != y->tick) return x->tick < y->tick;
    if (x->prio != y->prio) return x->prio < y->prio;
    return x->seq < y->seq;                       /* seq is unique: total order */
}

tl_heap_t *tl_heap_new(void)
{
    tl_heap_t *h = calloc(1, sizeof(*h));
    return h;
}

void tl_heap_free(tl_heap_t *h)
{
    if (!h) return;
    free(h->a);
    free(h);
}

static void grow(tl_heap_t *h)
{
    size_t ncap = h->cap ? h->cap * 2 : 256;
    tl_ev_t *na = realloc(h->a, ncap * sizeof(*na));
    if (!na) {
        /* Dropping an event would silently change the answer, so stop instead. */
        fprintf(stderr, "[tl_heap] out of memory growing to %zu events\n", ncap);
        abort();
    }
    h->a = na;
    h->cap = ncap;
}

uint64_t tl_heap_push(tl_heap_t *h, tl_tick_t tick, tl_prio_t prio, uint32_t kind,
                      void *arg, uint64_t aux)
{
    if (h->n == h->cap) grow(h);
    /* Designated, not positional: tick / seq / aux are all uint64_t, so a
     * later reorder of tl_ev_t would silently swap them under a positional
     * initializer and still compile clean. */
    tl_ev_t e = { .tick = tick, .prio = (uint8_t)prio, .kind = kind,
                  .seq = ++h->seq, .arg = arg, .aux = aux };
    size_t i = h->n++;
    if (h->n > h->peak) h->peak = h->n;
    while (i > 0) {                               /* sift up */
        size_t p = (i - 1) / 2;
        if (!less(&e, &h->a[p])) break;
        h->a[i] = h->a[p];
        i = p;
    }
    h->a[i] = e;
    return e.seq;
}

int tl_heap_pop(tl_heap_t *h, tl_ev_t *out)
{
    if (h->n == 0) return 0;
    *out = h->a[0];
    tl_ev_t last = h->a[--h->n];
    if (h->n > 0) {                               /* sift down */
        size_t i = 0;
        for (;;) {
            size_t l = 2 * i + 1, m = i;
            if (l < h->n && less(&h->a[l], &last)) m = l;
            if (l + 1 < h->n && less(&h->a[l + 1], m == i ? &last : &h->a[l])) m = l + 1;
            if (m == i) break;
            h->a[i] = h->a[m];
            i = m;
        }
        h->a[i] = last;
    }
    return 1;
}

size_t tl_heap_size(const tl_heap_t *h)
{
    return h->n;
}

uint64_t tl_heap_peak_size(const tl_heap_t *h)
{
    return h->peak;
}
