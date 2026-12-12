/**
 * File: src/tools/tgen_run.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2025-10-21
 * Description:
 *   Command-line tool to configure and trigger the FPGA traffic generator
 *   over BAR2 AVMM. Wraps the tgen_* API from traffic_generator.h.
 *
 * Usage: sudo ./bin/tgen_run --bdf <BDF> --addr <hex> [options]
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <getopt.h>

#include "device/traffic_generator.h"

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: sudo %s [options]\n"
        "\n"
        "  --bdf    <BDF>   PCI device BDF (e.g. 0000:bd:00.1) [REQUIRED]\n"
        "  --addr   <hex>   Start byte address for requests     [REQUIRED]\n"
        "  --times  <N>     Number of requests to issue (default: 1)\n"
        "  --stride <N>     Address increment per request in bytes (default: 64)\n"
        "  --write          Issue write requests (default: read)\n"
        "  --pattern <hex>  64-bit write-data seed (default: 0)\n"
        "  --delta   <hex>  Pattern increment per write request (default: 0)\n"
        "  --hint    <N>    Cache-hint bits [3:0] forwarded to AXI user (default: 0)\n"
        "  --hdm            Address is in the device HDM range (sets a{r,w}user[5]).\n"
        "                   Required per Intel CXL IP UG §2.2.2.4 for HDM PAs.\n"
        "\n"
        "Examples:\n"
        "  # 8 read requests at physical address 0x100000000, 64-byte stride\n"
        "  sudo %s --bdf 0000:bd:00.1 --addr 0x100000000 --times 8\n"
        "\n"
        "  # 16 write requests with incrementing pattern\n"
        "  sudo %s --bdf 0000:bd:00.1 --addr 0x100000000 \\\n"
        "          --times 16 --write --pattern 0xdeadbeef --delta 0x40\n",
        prog, prog, prog);
}

int main(int argc, char **argv)
{
    /* ---- defaults ---- */
    char     bdf[64]   = {0};
    uint64_t addr      = 0;
    int      addr_set  = 0;
    uint32_t times     = 1;
    uint32_t stride    = 64;
    int      is_write   = 0;
    uint64_t pattern    = 0;
    uint64_t delta      = 0;
    uint8_t  hint       = 0;
    int      target_hdm = 0;

    /* ---- option table ---- */
    static struct option opts[] = {
        {"bdf",     required_argument, 0, 'b'},
        {"addr",    required_argument, 0, 'a'},
        {"times",   required_argument, 0, 'n'},
        {"stride",  required_argument, 0, 's'},
        {"write",   no_argument,       0, 'w'},
        {"pattern", required_argument, 0, 'p'},
        {"delta",   required_argument, 0, 'd'},
        {"hint",    required_argument, 0, 'h'},
        {"hdm",     no_argument,       0, 'm'},
        {0, 0, 0, 0}
    };

    int c, idx;
    while ((c = getopt_long(argc, argv, "b:a:n:s:wp:d:h:m", opts, &idx)) != -1) {
        switch (c) {
        case 'b': strncpy(bdf, optarg, sizeof(bdf) - 1); break;
        case 'a': addr = strtoull(optarg, NULL, 0); addr_set = 1; break;
        case 'n': times  = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 's': stride = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 'w': is_write = 1; break;
        case 'p': pattern = strtoull(optarg, NULL, 0); break;
        case 'd': delta   = strtoull(optarg, NULL, 0); break;
        case 'h': hint    = (uint8_t)strtoul(optarg, NULL, 0); break;
        case 'm': target_hdm = 1; break;
        default:  usage(argv[0]); return 1;
        }
    }

    if (bdf[0] == '\0') {
        fprintf(stderr, "Error: --bdf is required.\n\n");
        usage(argv[0]);
        return 1;
    }
    if (!addr_set) {
        fprintf(stderr, "Error: --addr is required.\n\n");
        usage(argv[0]);
        return 1;
    }

    /* ---- print configuration ---- */
    printf("Traffic Generator Configuration\n");
    printf("  BDF     : %s\n",          bdf);
    printf("  Address : 0x%016lx\n",    addr);
    printf("  Times   : %u\n",          times);
    printf("  Stride  : %u bytes\n",    stride);
    printf("  Mode    : %s\n",          is_write ? "WRITE" : "READ");
    if (is_write) {
        printf("  Pattern : 0x%016lx\n", pattern);
        printf("  Delta   : 0x%016lx\n", delta);
    }
    printf("  Hint    : 0x%x\n",        hint);
    printf("  Target  : %s\n",          target_hdm ? "HDM" : "host");
    printf("\n");

    /* ---- open BAR ---- */
    tgen_handle_t h;
    if (tgen_open(&h, bdf) != 0) {
        perror("tgen_open");
        return 1;
    }

    /* ---- run task ---- */
    tgen_status_t status;
    tgen_config_t cfg = {
        .address       = addr,
        .pattern       = pattern,
        .pattern_delta = delta,
        .times         = times,
        .stride        = stride,
        .cache_hint    = hint,
        .is_write      = is_write,
        .target_hdm    = target_hdm,
    };

    int rc = tgen_run(&h, &cfg, &status);
    printf("Status: %s\n", tgen_status_str(status));

    /* ---- cleanup ---- */
    tgen_close(&h);
    return (rc == 0) ? 0 : 1;
}
