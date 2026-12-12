/* tl_predictor.h — ds s3.4 hash_counter, verbatim:
 *   index = hash(line_address >> 6, seed) & (entries - 1)
 *   count[index] = min(count[index] + 1, counter_max)
 *   admit = count[index] > promotion_threshold          (evaluated AFTER the increment)
 * Epoch reset is lazy: epoch_of(tick) = tick / epoch_ticks; a counter whose
 * stamp != current epoch reads as 0.  Same tick on the boundary: reset first. */
#ifndef TL_PREDICTOR_H
#define TL_PREDICTOR_H
#include "tl_types.h"
typedef struct {
    uint32_t entries, promotion_threshold, counter_max;
    uint64_t seed; tl_tick_t epoch_ticks;   /* 0 = never reset */
    uint8_t  *count; uint64_t *epoch_stamp;
    uint64_t lookups, admits, resets_observed;
} tl_predictor_t;
int  tl_predictor_init(tl_predictor_t *p, uint32_t entries, uint32_t threshold, uint32_t counter_max, uint64_t seed, tl_tick_t epoch_ticks);
void tl_predictor_free(tl_predictor_t *p);
/* one call per line_access (ds s3.4: retries / queueing / returns / evictions do NOT count) */
int  tl_predictor_touch(tl_predictor_t *p, uint64_t line_address, tl_tick_t now);   /* 1 = admit (hot) */
#endif
