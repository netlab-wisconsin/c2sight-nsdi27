/* Pure sixteen-line address-family selection, ds section 13. */
#include "ccr_walk.h"
#include <string.h>

int ccr_walk_choose(const plat_addr_map_t *map, const gd_map_t *imc,
                    int cha, int box, uint64_t chunk_pa, uint64_t chunk_bytes,
                    plat_walk_t *out)
{
    if (!map || !imc || !out || imc->seed_box < 0 || chunk_bytes < 1024 ||
        ((imc->seed_pa ^ chunk_pa) & ~PLAT_ADDR_WIN_MASK)) return -1;
    memset(out, 0, sizeof(*out));
    plat_walk_lin_t lin[2];
    for (int k = 1; k <= 2; k++) {
        lin[k-1].mask = imc->term[k];
        lin[k-1].val = ((imc->seed_box >> k) & 1) ^
                       gd_map_parity(imc->seed_pa, imc->term[k]) ^ ((box >> k) & 1);
    }
    plat_walk_t full;
    if (plat_walk_solve_lin(map, cha, 0, 0, lin, 2, &full)) return -1;
    if (full.base < chunk_pa || full.base - chunk_pa >= chunk_bytes) return -1;
    *out = full;
    out->m = 0;
    memset(out->basis, 0, sizeof(out->basis));
    for (int k = 0; k < full.m && out->m < 4; k++) {
        out->basis[out->m++] = full.basis[k];
        int ok = 1;
        uint32_t sets[16];
        for (int i = 0; i < (1 << out->m); i++) {
            uint64_t pa = plat_walk_addr(out, (uint32_t)i, 0);
            sets[i] = plat_addr_set_of(map, pa);
            if (pa < chunk_pa || pa - chunk_pa > chunk_bytes - 64 ||
                sets[i] == UINT32_MAX || gd_map_box_of(imc, pa) != box ||
                plat_addr_cha_of(map, pa) != cha) ok = 0;
            for (int j = 0; j < i; j++) if (sets[i] == sets[j]) ok = 0;
        }
        if (!ok) out->basis[--out->m] = 0;
    }
    if (out->m != 4) { memset(out, 0, sizeof(*out)); return -1; }
    return 0;
}
