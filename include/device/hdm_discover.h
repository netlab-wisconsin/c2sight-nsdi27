/**
 * File: include/device/hdm_discover.h
 * Author: Peichen Guo
 * Description:
 *   Discover and allocate from the CPU-less NUMA node that backs CXL
 *   HDM (host-managed device memory). The coherence-test matrix needs
 *   to be able to allocate test pages from EITHER regular host DRAM OR
 *   the HDM node to compare DCOH behaviour against memory origin.
 *
 *   Discovery ladder (each step falls back to the next):
 *     1. /sys/bus/cxl/devices/region*\/target_node  (authoritative on
 *        recent kernels with the CXL driver loaded).
 *     2. /sys/devices/system/node/node*\/cpulist    (empty cpulist +
 *        non-zero MemTotal → very likely a CXL node on this hardware).
 *     3. Caller-supplied override.
 *
 *   Why hdm_verify_page exists: numa_alloc_onnode + memset only
 *   *requests* placement on the target node. If the node is exhausted
 *   or zone-reclaim is off, the kernel silently spills to a fallback
 *   node and the test thinks it's measuring HDM when it isn't. We call
 *   get_mempolicy(MPOL_F_NODE|MPOL_F_ADDR) per page and abort on
 *   mismatch.
 */

#ifndef __HDM_DISCOVER_H__
#define __HDM_DISCOVER_H__

#include <stddef.h>
#include <stdint.h>

/* Returns 0 on success and fills *out_node with the CXL HDM node id;
 * returns -1 if no candidate was found. Diagnostic prints go to stderr. */
int hdm_discover(int *out_node);

/* Allocate @bytes from NUMA node @node. Pages are faulted in (so the
 * kernel commits the placement) but NOT mlock'd — the caller decides.
 * Returns NULL on failure. */
void *hdm_alloc(size_t bytes, int node);

void hdm_free(void *p, size_t bytes);

/* Verify that the page containing @p is currently placed on @expected_node.
 * Returns 0 on match, -1 on mismatch / get_mempolicy error. */
int hdm_verify_page(const void *p, int expected_node);

/* Where the PHYSICAL range [pa, pa+bytes) sits against NUMA @node, read from
 * the kernel's memory-block map (/sys/devices/system/node/nodeN/memoryM).
 *
 * This is the proof behind target_hdm. The NUMA node of a VIRTUAL page
 * (hdm_verify_page) says where the kernel put it; the device is handed a PA,
 * and a{r,w}user[5] must match the PA or the DCOH MSHR wedges until a power
 * cycle. So a caller derives the bit from this answer and never from a flag:
 *   HDM_PA_INSIDE   every memory block of the range belongs to @node
 *   HDM_PA_OUTSIDE  none does
 *   HDM_PA_MIXED    the range straddles the window -- refuse
 *   -1              the map cannot be read -- refuse; never "no constraint"
 */
enum { HDM_PA_OUTSIDE = 0, HDM_PA_INSIDE = 1, HDM_PA_MIXED = 2 };
int hdm_pa_membership(uint64_t pa, uint64_t bytes, int node);

#endif /* __HDM_DISCOVER_H__ */
