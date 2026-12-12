#ifndef CCR_WALK_H
#define CCR_WALK_H

#include "platform/plat_walk.h"
#include "../cha_imc_bottleneck/gd_map.h"

/* Pure candidate construction, ds section 13. Hardware verification remains
 * in ccr_pool_build. All sixteen addresses must fit the allocation and occupy
 * different sets. Returns 0 or -1; no partial family is returned as success. */
int ccr_walk_choose(const plat_addr_map_t *map, const gd_map_t *imc,
                    int cha, int box, uint64_t chunk_pa, uint64_t chunk_bytes,
                    plat_walk_t *out);

#endif
