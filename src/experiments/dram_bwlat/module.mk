# src/experiments/dram_bwlat/module.mk
#
# DRAM bandwidth-latency: how four cold-read requester paths (IntraC, InterC,
# InterD, InterCD) slow down as one memory controller's verified read bandwidth
# rises, and whether the same probe still slows down when the bandwidth goes to
# a DIFFERENT controller. Both arms use one common home-CHA set with one
# uniform weight template, so the only axis that moves is the controller.
#
# Design spec:    doc/specs/2026-08-28-dram-bwlat-ds.zh.md
# Execution plan: doc/specs/2026-08-28-dram-bwlat-plan.zh.md
#
# Why each non-layer dependency is on the line:
#   gd_map.c      the fitted PA -> imc_box XOR term set plus the per-window
#                 seed/shadow verification. It is PURE and already
#                 path-neutral; the term set (8,14,22|8,11,17,25) is a rig
#                 fact, not this experiment's opinion, and a second copy is
#                 how the two experiments' address models would drift.
#   gd_press.c    the home-local host pressure pool: pinned workers, an
#                 ABSOLUTE bytes/s issue-paced token bucket, and the BALLAST
#                 mode the matched solo windows need. Its four invariants (no
#                 wrap, no stores, ballast-not-parking, per-worker sink) were
#                 each a measured bug on this rig once already.
#   gd_probe.c    the blocked-random dependent chase over an address LIST and
#                 its p25/p50/p75/p95/p99 reduction. This is the IntraC /
#                 InterC probe.
#   gd_pmon.c     the two-pass CHA + per-box iMC + M2M shutter, gd_win_net()'s
#                 unscaled WORK-IDLE arithmetic, and the label-keyed box
#                 lookup. Its counter tables are exactly the ones this ds asks
#                 for (DIR_LOOKUP / HITME_HIT / CLOCKTICKS + CAS_RD/WR + RPQ +
#                 M2M reads on `base`; TOR/RxC + RPQ occupancy on `queue`).
#   hi_chain.c    the ONE chase-chain builder in this repo, plus the
#                 `hi_flush_opt` clflushopt shim db_pool.c's flush needs.
#   ipm_class.c   the HOST arm of the PA -> imc_box classifier: db_pool has to
#                 measure one seed and >= 16 shadow lines per physical window.
#                 ipm_vector.c is its purity/dominant arithmetic.
#   ipm_topo.c    boot id, SNC mode and the NUMA <-> socket map, which are what
#                 `mapping_epoch` is built from.
#   plat_pmon_imc.c   the per-box iMC/M2M reader. It is NOT in PLAT_FULL_SRCS.
#   DEV_TGEN_SRCS     the traffic generator: the InterD / InterCD serialized
#                 `RdCurr` probe drives it, and ipm_class.h carries a
#                 tgen_handle_t field regardless.
#   DEV_HDM_SRCS      hdm_discover(), for the HDM physical range db_dev refuses
#                 to drive with target_hdm = 0. Needs -lnuma.
#   PLAT_WALK_SRCS    plat_addr_map: the measured PA -> CHA table plus the
#                 per-line hammer the pool build and its cross-check need.
DBW_D := src/experiments/dram_bwlat
PROG_dram_bwlat_probe_SRCS := \
    $(DBW_D)/dram_bwlat_probe.c \
    $(DBW_D)/db_plan.c \
    $(DBW_D)/db_pool.c \
    $(DBW_D)/db_dev.c \
    src/experiments/cha_imc_bottleneck/gd_map.c \
    src/experiments/cha_imc_bottleneck/gd_pmon.c \
    src/experiments/cha_imc_bottleneck/gd_press.c \
    src/experiments/cha_imc_bottleneck/gd_probe.c \
    src/experiments/home_interference/hi_chain.c \
    src/experiments/imc_pa_mapping/ipm_class.c \
    src/experiments/imc_pa_mapping/ipm_topo.c \
    src/experiments/imc_pa_mapping/ipm_vector.c \
    src/platform/plat_pmon_imc.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_dram_bwlat_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,dram_bwlat_probe))
TESTS += dram_bwlat_probe
