/**
 * File: src/tools/tgen_pw_probe.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-09-10
 * Description:
 *   Read-only capability probe for the traffic generator's PARTIAL-WRITE byte
 *   strobe (design: doc/specs/2026-09-10-partial-write-paths-lat-bw-ds.zh.md).
 *
 *   WHAT IT IS FOR. A partial write is not a payload knob: a strobe with any
 *   byte deasserted makes the CXL IP emit WOWrInv where the full line emits
 *   WOWrInvF, and WrInv where it emits ItoMWr. On a bitstream WITHOUT the
 *   strobe bank the mask write vanishes into the walker bank's reserved tail,
 *   reads return 0, and the engine keeps driving all-ones — so the task
 *   completes, the op count is right, the latency is plausible, and the row is
 *   a FULL-LINE measurement filed under a partial-write name. There is no
 *   error and no counter that disagrees. This tool is how you find out first.
 *
 *   IT TOUCHES NOTHING. Four 64-bit BAR reads per bank and no writes: no task
 *   is launched, no config register is changed, no coherence traffic is
 *   generated. Safe to run against a device another process is using, though
 *   the two readback registers are only meaningful when that port is idle.
 *
 * Usage: sudo ./bin/tgen_pw_probe [--bdf 0000:bd:00.1]
 * Exit:  0 = this image supports partial writes; 1 = it does not; 2 = usage.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device/avmm.h"
#include "device/traffic_generator.h"

int main(int argc, char **argv)
{
    const char *bdf = "0000:bd:00.1";
    struct avmm_mem m;
    uint64_t ts = 0, id[2] = {0, 0};
    int p, ok, i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--bdf") && i + 1 < argc) { bdf = argv[++i]; }
        else {
            fprintf(stderr, "Usage: sudo %s [--bdf BDF]\n", argv[0]);
            return 2;
        }
    }

    /* BAR2 read-only. Deliberately NOT tgen_open(): that path is for driving
     * the generator, and this tool must not be able to change anything. */
    if (avmm_mem_open(&m, bdf, 2, 0) != 0) {
        fprintf(stderr, "tgen_pw_probe: cannot map BAR2 of %s: %s\n"
                        "  (need root, and PCIe COMMAND must have Memory-Space "
                        "+ Bus-Master set:\n"
                        "   sudo setpci -s %s COMMAND=0x006)\n",
                bdf, strerror(errno), bdf);
        return 1;
    }
    if (avmm_mem_read64(&m, TIMESTAMP_OFFSET, &ts) != 0) {
        fprintf(stderr, "tgen_pw_probe: TIMESTAMP read failed\n");
        avmm_mem_close(&m);
        return 1;
    }
    printf("bdf              : %s\n", bdf);
    printf("RTL TIMESTAMP    : 0x%016llx\n", (unsigned long long)ts);

    for (p = 0; p < 2; p++)
        (void)avmm_mem_read64(&m, (off_t)TGEN_PW_ID_REG(p), &id[p]);

    printf("TGEN_PW_ID p1    : 0x%016llx  (0x%04x)\n",
           (unsigned long long)id[1], (unsigned)TGEN_PW_ID_REG(1));
    printf("TGEN_PW_ID p0    : 0x%016llx  (0x%04x)\n",
           (unsigned long long)id[0], (unsigned)TGEN_PW_ID_REG(0));
    printf("expected         : 0x%016llx\n",
           (unsigned long long)TGEN_PW_ID_EXPECT);

    ok = (id[1] == TGEN_PW_ID_EXPECT) && (id[0] == TGEN_PW_ID_EXPECT);
    if (!ok) {
        printf("\nverdict          : NO PARTIAL-WRITE SUPPORT in this image.\n"
               "  0x%04x is the walker bank's reserved tail here: writes are\n"
               "  dropped and reads return 0. Every --wstrb path refuses\n"
               "  rather than run, because a dropped mask produces an ordinary\n"
               "  FULL-LINE WOWrInvF/ItoMWr that would be filed as WOWrInv/WrInv.\n"
               "  Build and load an image from RTL with TIMESTAMP >= 2026-09-10\n"
               "  (doc/build.md), then re-run this.\n",
               (unsigned)TGEN_PW_ID_REG(1));
        avmm_mem_close(&m);
        return 1;
    }

    printf("\nverdict          : partial writes SUPPORTED (\"PW\" v%u, witness=%u)\n",
           (unsigned)((id[1] >> 16) & 0xFFu),
           (unsigned)((id[1] >> 24) & 0xFFu));

    /* The strobe bank and its witness. Both banks, because a mask left in the
     * idle port is exactly the sticky-config leak the driver's disarm exists
     * to prevent — and seeing it here is how you catch a tool that crashed
     * before its disarm ran. The witness pair is valid only while that port is
     * quiescent; it crosses from the AXI clock without a shutter. */
    for (p = 1; p >= 0; p--) {
        uint64_t w = 0, wit = 0, pb = 0;
        (void)avmm_mem_read64(&m, (off_t)TGEN_PW_WSTRB_REG(p), &w);
        (void)avmm_mem_read64(&m, (off_t)TGEN_PW_WITNESS_REG(p), &wit);
        (void)avmm_mem_read64(&m, (off_t)TGEN_PW_PBEATS_REG(p), &pb);
        printf("port %d           : wstrb=0x%016llx (%s, %u B)  "
               "witness=0x%016llx  pbeats=%llu%s\n",
               p, (unsigned long long)w,
               tgen_wstrb_name(w) ? tgen_wstrb_name(w) : "custom",
               tgen_wstrb_bytes(w), (unsigned long long)wit,
               (unsigned long long)(pb & TGEN_PW_PBEATS_MASK),
               w == TGEN_WSTRB_FULL ? "" :
                 "   <-- ARMED PARTIAL: sticky, and the next full-line write "
                 "on this port would silently become a partial one");
    }
    avmm_mem_close(&m);
    return 0;
}
