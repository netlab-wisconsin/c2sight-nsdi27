/* tl_addr.h — ds s3.2 / s3.2.1: trace addresses are logical; a deterministic
 * page map gives a sim PA; cha/sf_set/imc maps come from the host profile.
 * Every mode is recorded in the manifest as `assumed` unless it is the
 * measured plat_addr_map inside its verified range. */
#ifndef TL_ADDR_H
#define TL_ADDR_H
#include "tl_types.h"
#include "platform/plat_addr_map.h"

typedef enum { TL_PMAP_IDENTITY = 0, TL_PMAP_HASH = 1 } tl_pmap_mode_t;
typedef enum { TL_CHA_MOD = 0, TL_CHA_HASHMOD = 1, TL_CHA_MEASURED = 2 } tl_cha_mode_t;

typedef struct {
    /* page map */
    tl_pmap_mode_t pmap_mode; uint64_t page_bytes; uint64_t seed; int pa_bits;
    /* per-socket topology */
    int n_cha[TL_SOCK_N]; int n_imc[TL_SOCK_N];
    tl_cha_mode_t cha_mode; uint32_t sf_sets; uint32_t imc_interleave_bytes;
    const plat_addr_map_t *measured[TL_SOCK_N];     /* TL_CHA_MEASURED only */
    /* first-touch page table (open addressing) */
    uint64_t *pt_key, *pt_val; size_t pt_cap, pt_n;
    uint8_t  *frame_used; uint64_t n_frames;
    uint64_t pages_touched;                          /* -> manifest / report */
} tl_addr_map_t;

int      tl_addr_init(tl_addr_map_t *m, tl_pmap_mode_t pmap, uint64_t page_bytes, uint64_t seed, int pa_bits,
                      const int n_cha[TL_SOCK_N], const int n_imc[TL_SOCK_N], tl_cha_mode_t cha_mode,
                      uint32_t sf_sets, uint32_t imc_interleave_bytes);
void     tl_addr_free(tl_addr_map_t *m);
/* logical -> sim PA; first touch of a page assigns its frame.  Deterministic in
 * (seed, touch order). Returns UINT64_MAX when no PA could be assigned -- the
 * frames are exhausted, the page table could not grow, or @m is not live.  The
 * map is unchanged in every one of those cases, so pages_touched still counts
 * exactly the pages that hold a frame.
 * TL_PMAP_IDENTITY is sim_pa == logical by definition: it does NOT clamp to
 * pa_bits, and its n_frames bound does not apply. */
uint64_t tl_addr_sim_pa(tl_addr_map_t *m, uint64_t logical);
/* home-socket CHA id in [0, n_cha[home]);  -1 = outside the measured map's verified range (fatal for the run),
 * and also -1 for a bad @home or a map that never initialised (never a division by zero) */
int      tl_addr_cha(const tl_addr_map_t *m, tl_sock_t home, uint64_t sim_pa);
/* (sim_pa >> 6) % sf_sets (ds default); UINT32_MAX -- never 0 -- when the map cannot answer,
 * matching plat_addr_set_of(): ds s3.2.1 forbids reading "unverified" as "set 0" */
uint32_t tl_addr_sf_set(const tl_addr_map_t *m, uint64_t sim_pa);
/* (sim_pa / interleave) % n_imc; -1 for a bad @home or an uninitialised map */
int      tl_addr_imc(const tl_addr_map_t *m, tl_sock_t home, uint64_t sim_pa);
uint64_t tl_splitmix64(uint64_t x);                                    /* the one hash everyone uses */
#endif
