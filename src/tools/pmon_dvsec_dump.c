/**
 * File: src/tools/pmon_dvsec_dump.c
 * Description: Entry point for PMON Discovery Tool.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <inttypes.h>
#include <stdbool.h>
#include "tools/pmon_dvsec.h"
#include "tools/dvsec.h"

void print_usage(const char *prog) {
    fprintf(stderr, "Usage:\n");
    fprintf(stderr, "  %s --find_pmon\n", prog);
    fprintf(stderr, "  %s --bdf <bdf> [OPTIONS]\n", prog);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  --global           Dump Global Discovery block\n");
    fprintf(stderr, "  --type <id>        List units matching specific Type ID\n");
    fprintf(stderr, "  --dump             Dump entire Discovery Table\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    if (strcmp(argv[1], "--find_pmon") == 0) {
        int count = find_pmon_discovery_bdf();
        if (count == 0) printf("No PMON discovery devices found.\n");
        return 0;
    }
    
    if (strcmp(argv[1], "--bdf") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Error: Missing BDF argument.\n");
            print_usage(argv[0]);
            return 1;
        }
        const char *bdf = argv[2];
        
        if (argc < 4) {
            fprintf(stderr, "Error: No action specified for BDF %s.\n", bdf);
            print_usage(argv[0]);
            return 1;
        }

        int mem_fd;
        uint64_t phys_addr;
        void *table_ptr = map_pmon_table(bdf, &mem_fd, &phys_addr);
        
        if (!table_ptr) {
            fprintf(stderr, "Failed to map PMON Discovery Table for %s (Check BDF or sudo)\n", bdf);
            return 1;
        }

        bool action_taken = false;
        
        for (int i = 3; i < argc; i++) {
            
            if (strcmp(argv[i], "--global") == 0) {
                action_taken = true;
                uncore_global_discovery_t gbl;
                if (get_global_discovery(table_ptr, &gbl) == 0) {
                    printf("\n[Global Discovery for %s]\n", bdf);
                    printf("  Max Units: %u\n", (unsigned)gbl.max_units);
                    printf("  Stride:    %u QWORDS\n", (unsigned)gbl.stride);
                    printf("  Global Ctl: 0x%" PRIx64 "\n", gbl.global_ctl_addr);
                } else {
                    printf("Failed to get global discovery.\n");
                }
            }

            else if (strcmp(argv[i], "--type") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "Error: --type requires an ID argument.\n");
                    unmap_pmon_table(table_ptr, phys_addr, mem_fd);
                    return 1;
                }
                action_taken = true;
                uint16_t type_id = (uint16_t)strtoul(argv[++i], NULL, 0);
                
                #define MAX_UNITS 256
                uint64_t addrs[MAX_UNITS];
                uint32_t ctl_offs[MAX_UNITS];
                uint32_t ctr_offs[MAX_UNITS];

                int found = get_units_by_type(table_ptr, type_id, addrs, ctl_offs, ctr_offs, MAX_UNITS);
                if (found < 0) { printf("Error reading units.\n"); return 1; }

                printf("\n[Found %d units of Type 0x%x on %s]\n", found, type_id, bdf);
                for (int u = 0; u < found; u++) {
                    printf("  Unit %d: Base=0x%" PRIx64 " CtlOff=0x%x CtrOff=0x%x\n", 
                           u, addrs[u], ctl_offs[u], ctr_offs[u]);
                }
            }

            else if (strcmp(argv[i], "--dump") == 0) {
                action_taken = true;
                dump_pmon_dvsec(table_ptr);
            }
        }

        unmap_pmon_table(table_ptr, phys_addr, mem_fd);

        if (!action_taken) {
            print_usage(argv[0]);
            return 1;
        }
        return 0;
    } else {
        print_usage(argv[0]);
        return 1;
    }
}