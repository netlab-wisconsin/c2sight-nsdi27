/* tl_heap.h — ds s3.7: key (tick, event_priority, event_seq); same tick:
 * completion/state release first, then issue/arrival, then port actions. */
#ifndef TL_HEAP_H
#define TL_HEAP_H
#include "tl_types.h"
typedef enum { TL_PRIO_COMPLETE = 0, TL_PRIO_ISSUE = 1, TL_PRIO_PORT = 2 } tl_prio_t;
typedef struct {
    tl_tick_t tick;
    uint8_t   prio;
    uint32_t  kind;      /* engine-defined event kind */
    uint64_t  seq;       /* global, monotone; the tie-breaker */
    void     *arg;
    uint64_t  aux;
} tl_ev_t;
typedef struct tl_heap tl_heap_t;
tl_heap_t *tl_heap_new(void);
void       tl_heap_free(tl_heap_t *h);
/* returns the seq assigned */
uint64_t   tl_heap_push(tl_heap_t *h, tl_tick_t tick, tl_prio_t prio, uint32_t kind, void *arg, uint64_t aux);
int        tl_heap_pop(tl_heap_t *h, tl_ev_t *out);   /* 0 = empty */
size_t     tl_heap_size(const tl_heap_t *h);
uint64_t   tl_heap_peak_size(const tl_heap_t *h);     /* -> manifest, ds s7.4 "操作上限" */
#endif
