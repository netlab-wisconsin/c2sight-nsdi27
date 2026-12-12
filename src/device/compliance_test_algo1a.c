/**
 * File: src/device/compliance_test_algo1a.c
 * Description: Implementation of CXL Compliance Algorithm 1a runner
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/mman.h>
#include <inttypes.h>
#include <errno.h>

#include "device/avmm.h"
#include "device/compliance_test_algo1a.h"
#include "device/cafu_cfg.h" 

#define CL_SIZE_BYTES	64U
#define MAP_LEN		0x190000 

static inline uint64_t now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000ULL + t.tv_nsec / 1000000ULL;
}

static uint64_t mask_low_n_bytes(unsigned nbytes)
{
	if (nbytes >= 64) return 0xFFFFFFFFFFFFFFFFULL;
	if (nbytes == 0) return 0ULL;
	return (1ULL << nbytes) - 1ULL;
}

int run_algo1a(algo1a_config_t *cfg)
{
    if (!cfg || !cfg->bdf) return -1;

    // Default mask logic from original code
    uint64_t bytemask = mask_low_n_bytes(cfg->Y > 64 ? 64 : cfg->Y);
    const uint8_t pattern_size = 4;
    const uint32_t pattern_param = 0;

    // Algorithm settings (Hardcoded based on original requirements)
    uint8_t algorithm = CAFU_ALG_DISABLED;
    uint8_t self_check = 0;
    uint8_t n_addr_incr = (uint8_t)cfg->N;
    uint8_t n_sets = (uint8_t)cfg->M;
    uint8_t n_loops = (uint8_t)cfg->L;
    uint8_t addr_is_va = 0; // We always pass physical addresses now
    uint8_t protocol = CAFU_PROTO_CXL_CACHE;
    uint8_t wr_sem_cache = CAFU_WSC_DIRTY_WRINV;
    uint8_t exe_rd_sem = CAFU_RSEM_RDCURR;
    uint8_t ver_rd_sem = CAFU_RSEM_RDCURR;
    // uint8_t wr_sem_cache = CAFU_WSC_DIRTY_WOWRINV;
    // uint8_t exe_rd_sem = CAFU_RSEM_RDCURR;
    // uint8_t ver_rd_sem = CAFU_RSEM_RDCURR;

    // Map BAR0 (CAF_CFG)
    char path[256];
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", cfg->bdf);

    int fd = open(path, O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open resource0");
        return 1;
    }

    uint8_t *map = mmap(NULL, MAP_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        perror("mmap resource0");
        close(fd);
        return 1;
    }

    volatile uint8_t *base = (volatile uint8_t *)(map + CAFU_ADDR_BASE_OFFSET);

    // --- Program Registers ---

    // Reg1/Reg2: Physical Addresses
    wr64(base, CAFU_STARTADDR1_OFFSET, cfg->phys_addr_start);
    wr64(base, CAFU_WRITEBACKADDR1_OFFSET, cfg->phys_addr_wb);

    // Reg3: Increment
    if(cfg->Y % CL_SIZE_BYTES != 0){
        fprintf(stderr, "Y must be multiple of 64\n");
        munmap((void *)map, MAP_LEN); close(fd);
        return 1;
    }
    unsigned incr_cl = cfg->Y / CL_SIZE_BYTES; 
    unsigned set_off_cl = cfg->S / CL_SIZE_BYTES;
    uint64_t inc = make_cafu_increment(incr_cl, set_off_cl);
    wr64(base, CAFU_INCREMENT_OFFSET, inc);

    // Reg4: Pattern
    uint64_t pat = make_cafu_pattern((uint32_t)cfg->P, 0);
    wr64(base, CAFU_PATTERN_OFFSET, pat);

    // Reg5: ByteMask
    wr64(base, CAFU_BYTEMASK_OFFSET, bytemask);

    // Reg6: PatternConfig
    uint64_t pcfg = make_cafu_pattern_cfg(pattern_size, pattern_param);
    wr64(base, CAFU_PATTERN_CFG_OFFSET, pcfg);

    // Reg7: Algo Config (Reset first)
    uint64_t algcfg = cafu_algcfg_make(CAFU_ALG_DISABLED, self_check,
        n_addr_incr, n_sets, n_loops, addr_is_va, protocol,
        wr_sem_cache, exe_rd_sem, ver_rd_sem);
    wr64(base, CAFU_ALGO_CFG_OFFSET, algcfg);

    // --- Kick off ---
    // printf("[Algo1a] Starting on BDF %s. Phys Addr: 0x%lx\n", cfg->bdf, cfg->phys_addr_start);
    
    algorithm = CAFU_ALG_1A; 
    algcfg = cafu_algcfg_make(algorithm, self_check,
        n_addr_incr, n_sets, n_loops, addr_is_va, protocol,
        wr_sem_cache, exe_rd_sem, ver_rd_sem);
    wr64(base, CAFU_ALGO_CFG_OFFSET, algcfg);

    // --- Poll for completion ---
    uint64_t start_ms = now_ms();
    uint64_t timeout_ms = (uint64_t)cfg->timeout_s * 1000ULL;
    int ret = 0;

    for (;;) {
        uint64_t afu_status = rd64(base, CAFU_DEVICE_AFU_STATUS1_OFFSET);
        uint64_t afu_busy = (afu_status >> CAFU_STATUS1_AFU_BUSY_SHIFT) 
                            & CAFU_STATUS1_AFU_BUSY_MASK;

        if (!afu_busy){
            // printf("[Algo1a] Completed in %llu ms\n", (unsigned long long)(now_ms() - start_ms));
            break;
        }
            
        if (now_ms() - start_ms >= timeout_ms) {
            fprintf(stderr, "[Algo1a] Timeout!\n");
            ret = 1;
            break;
        }
        usleep(1000); // 1ms sleep to avoid burning CPU
    }

    munmap((void *)map, MAP_LEN);
    close(fd);
    return ret;
}