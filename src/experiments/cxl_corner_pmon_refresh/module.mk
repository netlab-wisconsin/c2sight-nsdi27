# src/experiments/cxl_corner_pmon_refresh/module.mk
#
# The device-demand + device-flush PMON refresh campaign.
# Design spec:      doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md
# Execution sheet:  doc/specs/2026-09-08-cxl-corner-pmon-refresh-plan.zh.md
# Results:          python/experiments/cxl_corner_pmon_refresh/
#
# WHY A SEPARATE PROGRAM. ds section 8 lands this work in
# src/experiments/cacheline_latency/, and also says to check that directory's
# dirty work first. On 2026-09-08 a second session in this tree was editing
# main.c / device_arm.c / csl_internal.h there, so the refresh mode is its own
# binary that LINKS the same layers instead of editing those files.
#
# Two cross-directory objects are linked by name, which src/README.md allows
# for shared experiment code:
#   imc_pa_mapping/ipm_class.c + ipm_vector.c -- the validated iMC classifier
#       that ds section 3.2 requires this experiment to REUSE rather than
#       re-implement (it also is the DRAM positive control).
#   cha_imc_bottleneck/gd_map.c -- the seed-relative PA -> imc_box model.

CCR_D := src/experiments/cxl_corner_pmon_refresh

PROG_cxl_corner_refresh_probe_SRCS := \
    $(CCR_D)/main.c \
    $(CCR_D)/ccr_plan.c \
    $(CCR_D)/ccr_stat.c \
    $(CCR_D)/ccr_pmon.c \
    $(CCR_D)/ccr_pool.c \
    $(CCR_D)/ccr_walk.c \
    $(CCR_D)/ccr_state.c \
    $(CCR_D)/ccr_dev.c \
    src/experiments/imc_pa_mapping/ipm_class.c \
    src/experiments/imc_pa_mapping/ipm_vector.c \
    src/experiments/cha_imc_bottleneck/gd_map.c \
    src/platform/plat_pmon_imc.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) \
    $(COHERENCE_LS_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_cxl_corner_refresh_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,cxl_corner_refresh_probe))
TESTS += cxl_corner_refresh_probe
