# src/experiments/dram_rw_bwlat/module.mk
#
# Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md §8.
# Execution plan: doc/specs/2026-08-31-dram-bwlat-path2-path4-plan.zh.md.
#
# THIS EXPERIMENT IS dram_bwlat PLUS ONE AXIS, and this file is where that
# shows. Only three sources are new here; everything that decides an address,
# programs a counter or drives the FPGA is LINKED from the directory that owns
# it, by repo-relative path on the SRCS line. The object lands at
# build/<source path>.o, so a foreign source compiles once and is shared with
# every program that names it -- which is exactly why the two experiments
# cannot drift on the PA->imc_box model, the pool layout or the gate table.
#
#   dram_rw_bwlat_probe.c   the five-window bracket, the direction-aware
#                           arithmetic, the CSV row and the manifest
#   rw_plan.c               PURE: traffic_dir, figure, line_id, the two added
#                           gates, the frozen schema (tests/unit drives it)
#   rw_wprobe.c             the host CLFLUSH-triggered dirty-writeback probe
#                           (ds rev 2 §2.2.3). It is NOT in gd_probe.c: that
#                           file's chase IS the frozen dram_bwlat figure's y
#                           axis, and the read probe must stay byte-identical
#                           so it can serve as this campaign's regression base.
#   rw_pressure.c (+rw_nt.h) the read AND write worker pool. gd_press.c is NOT
#                           linked: it has no write mode, and giving it one
#                           would put an AVX2 codegen change inside the file
#                           whose issue pattern IS the frozen dram_bwlat
#                           figure's x axis. The two pools share the pacer
#                           through src/platform/plat_pace.c, and they take the
#                           same gd_slice_t db_pool hands out.
#
# Linked, not copied:
#   dram_bwlat/db_plan.c    vocabulary, eleven gates, the 89-column row block
#   dram_bwlat/db_pool.c    the uniform (CHA, IMC) arena and its three buckets
#   dram_bwlat/db_dev.c     the port-1 serialized RdCurr probe (host DRAM only)
#   cha_imc_bottleneck/gd_map.c    the fitted PA -> imc_box XOR model
#   cha_imc_bottleneck/gd_probe.c  the blocked-random dependent chase
#   cha_imc_bottleneck/gd_pmon.c   the one shutter over CHA + iMC + M2M
#   home_interference/hi_chain.c   the chain builder and the clflushopt shim
#   imc_pa_mapping/ipm_*.c         topology, classifier, vector helpers that
#                                  db_pool's window verification needs
#   platform/plat_pace.c           the L0 issue-paced token bucket
#   platform/plat_pmon_imc.c       uncore_imc_N / uncore_m2m_N handles; NOT in
#                                  PLAT_FULL_SRCS, so it is named here
#   DEV_HDM_SRCS                   hdm_discover(), which db_dev uses to REFUSE
#                                  an HDM PA rather than to drive one

RWB_D := src/experiments/dram_rw_bwlat
PROG_dram_rw_bwlat_probe_SRCS := \
    $(RWB_D)/dram_rw_bwlat_probe.c \
    $(RWB_D)/rw_plan.c \
    $(RWB_D)/rw_pressure.c \
    $(RWB_D)/rw_wprobe.c \
    src/experiments/dram_bwlat/db_plan.c \
    src/experiments/dram_bwlat/db_pool.c \
    src/experiments/dram_bwlat/db_dev.c \
    src/experiments/cha_imc_bottleneck/gd_map.c \
    src/experiments/cha_imc_bottleneck/gd_pmon.c \
    src/experiments/cha_imc_bottleneck/gd_probe.c \
    src/experiments/home_interference/hi_chain.c \
    src/experiments/imc_pa_mapping/ipm_class.c \
    src/experiments/imc_pa_mapping/ipm_topo.c \
    src/experiments/imc_pa_mapping/ipm_vector.c \
    src/platform/plat_pace.c \
    src/platform/plat_pmon_imc.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_dram_rw_bwlat_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,dram_rw_bwlat_probe))
TESTS += dram_rw_bwlat_probe

# Phase 0 (ds rev 2 §5.9): the capability gate the formal campaign refuses to
# start without. It answers three questions that cannot be answered from source
# -- what hint the device really drives (read back from the TGEN trace, since
# this rig has no protocol analyser), what media debt each of the four probes
# owes per op, and whether the iMC queue counters are alive on this part.
# It measures; it draws nothing.
PROG_rw_phase0_probe_SRCS := \
    $(RWB_D)/rw_phase0_probe.c \
    $(RWB_D)/rw_plan.c \
    $(RWB_D)/rw_wprobe.c \
    src/experiments/dram_bwlat/db_plan.c \
    src/experiments/dram_bwlat/db_dev.c \
    src/experiments/cha_imc_bottleneck/gd_pmon.c \
    src/platform/plat_pmon_imc.c \
    $(PLAT_FULL_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) $(DEV_CLST_SRCS)
PROG_rw_phase0_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,rw_phase0_probe))
TESTS += rw_phase0_probe
