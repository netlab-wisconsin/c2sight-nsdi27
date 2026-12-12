/* Address predicates at the actual actor seam: the sixteen emitted PAs,
 * including seed-relative iMC constants and the allocation boundary. */
#include <stdio.h>
#include <string.h>
#include "../../src/experiments/cxl_corner_pmon_refresh/ccr_walk.h"

int main(void)
{
    int fails = 0;
    for (int hi = 0; hi < 4; hi++) {
        plat_addr_map_t map;
        plat_addr_map_init(&map);
        map.base_pa = 0x180000000ull + ((uint64_t)hi << 22);
        map.base_cha = 3; map.linear = 1; map.nslice = 16;
        map.set_lo = 6; map.set_hi = 16;
        for (int b = 6; b <= 29; b++) map.delta[b] = (b * 5) & 15;
        gd_map_t imc;
        gd_map_init_ds(&imc);
        gd_map_set_seed(&imc, map.base_pa + 64, 2);
        plat_walk_t w;
        int cha = plat_addr_cha_of(&map, imc.seed_pa);
        if (ccr_walk_choose(&map, &imc, cha, 2, map.base_pa, 2ull << 20, &w)) {
            fails++; continue;
        }
        if (w.m != 4) fails++;
        uint32_t sets[16];
        for (int i = 0; i < 16; i++) {
            uint64_t pa = plat_walk_addr(&w, (uint32_t)i, 0);
            sets[i] = plat_addr_set_of(&map, pa);
            if (pa < map.base_pa || pa >= map.base_pa + (2ull << 20) ||
                gd_map_box_of(&imc, pa) != 2 || plat_addr_cha_of(&map, pa) != cha)
                fails++;
            for (int j = 0; j < i; j++) if (sets[i] == sets[j]) fails++;
        }
        if (!ccr_walk_choose(&map, &imc, cha, 2, map.base_pa, 64, &w)) fails++;
        if (!ccr_walk_choose(&map, &imc, cha, 2, map.base_pa + (1ull << 30),
                             2ull << 20, &w)) fails++;
        map.linear = 0;
        if (!ccr_walk_choose(&map, &imc, cha, 2, map.base_pa, 2ull << 20, &w)) fails++;
    }
    printf("ccr_walk_test: %d failures\n", fails);
    return fails != 0;
}
