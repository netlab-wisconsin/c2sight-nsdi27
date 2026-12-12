/**
 * File: src/tools/run_algo1a.c
 * Description: Command-line wrapper for CXL Compliance Algorithm 1a.
 * Allocates host memory, resolves physical addresses, and calls the library.
 * Build: gcc -O2 -Wall -o run_algo1a run_algo1a.c compliance_test_algo1a.c -I.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <getopt.h>
#include <sys/mman.h>
#include <errno.h>
#include "device/compliance_test_algo1a.h"

#define CL_SIZE_BYTES 64U

// Helper: Virtual to Physical Address Translation
static int vaddr_to_phys(void *v, uint64_t *phys_out)
{
    uintptr_t va = (uintptr_t)v;
    size_t pagesz = (size_t)sysconf(_SC_PAGESIZE);
    uintptr_t vpn = va / pagesz;
    size_t off   = va % pagesz;

    int fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd < 0) return -1;

    uint64_t entry;
    off_t pos = (off_t)vpn * sizeof(entry);
    ssize_t r = pread(fd, &entry, sizeof(entry), pos);
    close(fd);
    if (r != sizeof(entry)) return -1;

    // Check presence bit (Bit 63)
    if (!(entry & (1ULL << 63))) return -1;

    // PFN is bits 0-54
    uint64_t pfn = entry & ((1ULL << 55) - 1);
    *phys_out = (pfn * pagesz) + off;
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: sudo %s [options]\n"
        "  --Y <bytes>         address increment (default 64)\n"
        "  --P <hex>           pattern P (default 0xdeadbeaf)\n"
        "  --set-off <bytes>   per-set base offset (default N*64)\n"
        "  --N <int>           set size N (default 1024)\n"
        "  --M <int>           set number M (default 255)\n"
        "  --L <int>           loop number (default 255)\n"
        "  --timeout <sec>     poll timeout (default 3)\n"
        "  --bdf <string>      BDF (e.g. 0000:bd:00.0) [REQUIRED]\n",
        prog);
}

int main(int argc, char **argv)
{
    // 1. Initialize Configuration with Defaults
    algo1a_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    
    cfg.Y = CL_SIZE_BYTES;
    cfg.P = 0xdeadbeafULL;
    cfg.N = 1024;
    cfg.M = 255;
    cfg.L = 255;
    cfg.timeout_s = 3;
    
    // S (Set Offset) default depends on N, handled after parsing
    int s_provided = 0; 
    
    // Temp buffer for BDF string
    char bdf_str[64] = {0};

    // 2. Parse Arguments
    static struct option opts[] = {
        {"Y",       required_argument, 0, 'y'},
        {"P",       required_argument, 0, 'p'},
        {"S",       required_argument, 0, 's'}, // set-off
        {"set-off", required_argument, 0, 's'},
        {"N",       required_argument, 0, 'n'},
        {"M",       required_argument, 0, 'm'},
        {"L",       required_argument, 0, 'l'},
        {"timeout", required_argument, 0, 't'},
        {"bdf",     required_argument, 0, 'b'},
        {0, 0, 0, 0}
    };

    int c, idx;
    while ((c = getopt_long(argc, argv, "y:p:s:n:m:l:t:b:h", opts, &idx)) != -1) {
        switch (c) {
        case 'y': cfg.Y = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'p': cfg.P = strtoull(optarg, NULL, 0); break;
        case 's': cfg.S = (unsigned)strtoul(optarg, NULL, 0); s_provided = 1; break;
        case 'n': cfg.N = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'm': cfg.M = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'l': cfg.L = (unsigned)strtoul(optarg, NULL, 0); break;
        case 't': cfg.timeout_s = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'b': strncpy(bdf_str, optarg, sizeof(bdf_str) - 1); break;
        default: usage(argv[0]); return 1;
        }
    }

    if (bdf_str[0] == '\0') {
        fprintf(stderr, "Error: --bdf is required.\n");
        return 1;
    }
    cfg.bdf = bdf_str;

    // Apply default S if not provided
    if (!s_provided) {
        cfg.S = CL_SIZE_BYTES * cfg.N;
    }

    // 3. Allocate Host Memory (X and Z arrays)
    // Calculate required size based on parameters
    uint64_t arr_size = (uint64_t)(cfg.N + 1) * cfg.Y + (uint64_t)cfg.M * cfg.S; 
    size_t alloc_bytes = (arr_size + CL_SIZE_BYTES - 1) & ~(size_t)(CL_SIZE_BYTES - 1);
    
    // Ensure minimal size
    if (alloc_bytes < 4096) alloc_bytes = 4096;

    void *xp = NULL, *zp = NULL;
    if (posix_memalign(&xp, CL_SIZE_BYTES, alloc_bytes) ||
        posix_memalign(&zp, CL_SIZE_BYTES, alloc_bytes)) {
        perror("posix_memalign failed");
        return 1;
    }

    // Zero initialize
    memset(xp, 0, alloc_bytes);
    memset(zp, 0, alloc_bytes);

    // Lock memory to prevent swapping
    if (mlock(xp, alloc_bytes) || mlock(zp, alloc_bytes)) {
        perror("mlock failed (try running as root?)");
        free(xp); free(zp);
        return 1;
    }

    // 4. Resolve Physical Addresses
    // Note: This requires the program to run as root (CAP_SYS_ADMIN)
    if (vaddr_to_phys(xp, &cfg.phys_addr_start) || 
        vaddr_to_phys(zp, &cfg.phys_addr_wb)) {
        fprintf(stderr, "Failed to resolve physical addresses. Require root privileges.\n");
        free(xp); free(zp);
        return 1;
    }

    printf("Configuration:\n");
    printf("  BDF: %s\n", cfg.bdf);
    printf("  Y=%u, P=0x%lx, S=%u, N=%u, M=%u, L=%u\n", 
           cfg.Y, cfg.P, cfg.S, cfg.N, cfg.M, cfg.L);
    printf("  Memory Allocated: %zu bytes\n", alloc_bytes);
    printf("  Start Addr (Phys): 0x%lx\n", cfg.phys_addr_start);
    printf("  WB    Addr (Phys): 0x%lx\n", cfg.phys_addr_wb);

    // 5. Call Library Function
	uint64_t *val = (uint64_t*)xp;
	printf("Sample Data X[0]: 0x%016lx\n", *val);
    int ret = run_algo1a(&cfg);

    if (ret == 0) {
        printf("Algorithm completed successfully.\n");
        
        // Optional: Print first cacheline of X to see if anything changed (debug)
        uint64_t *val = (uint64_t*)xp;
        printf("Sample Data X[0]: 0x%016lx\n", *val);
    } else {
        printf("Algorithm failed or timed out.\n");
    }

    // 6. Cleanup
    munlock(xp, alloc_bytes);
    munlock(zp, alloc_bytes);
    free(xp);
    free(zp);

    return ret;
}