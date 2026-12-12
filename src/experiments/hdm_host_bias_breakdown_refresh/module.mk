# src/experiments/hdm_host_bias_breakdown_refresh/module.mk
#
# The HDM Host-Bias device-demand breakdown refresh.
# Design spec:      doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md
# Execution sheet:  doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-plan.zh.md
# Results:          doc/opened_issues/hdm_host_bias_breakdown_refresh/
#
# WHY IT LINKS cxl_corner_pmon_refresh INSTEAD OF EXTENDING IT. The execution
# sheet says to reuse that instrument, and the parts that transfer -- the two
# shutters, the paired arms, the state constructor, the device opcode table,
# the block statistics -- are linked here by name, which src/README.md allows
# for shared experiment code. What does NOT transfer is its matrix: its 84
# corners are host DRAM and its coverage.csv is frozen against them, so the
# HDM matrix, the HDM pool and this spec's CSV schema live here.
#
# The imc_pa_mapping classifier comes along because ccr_pool.c (the host-DRAM
# positive controls' pool builder) requires it.

HHB_D := src/experiments/hdm_host_bias_breakdown_refresh
CCR_SHARED := src/experiments/cxl_corner_pmon_refresh

PROG_hdm_hb_refresh_probe_SRCS := \
    $(HHB_D)/main.c \
    $(HHB_D)/hhb_plan.c \
    $(HHB_D)/hhb_pool.c \
    $(CCR_SHARED)/ccr_plan.c \
    $(CCR_SHARED)/ccr_stat.c \
    $(CCR_SHARED)/ccr_pmon.c \
    $(CCR_SHARED)/ccr_pool.c \
    $(CCR_SHARED)/ccr_walk.c \
    $(CCR_SHARED)/ccr_state.c \
    $(CCR_SHARED)/ccr_dev.c \
    src/experiments/imc_pa_mapping/ipm_class.c \
    src/experiments/imc_pa_mapping/ipm_vector.c \
    src/experiments/cha_imc_bottleneck/gd_map.c \
    src/platform/plat_pmon_imc.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) \
    $(COHERENCE_LS_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) $(DEV_HDM_TRACE_SRCS)
PROG_hdm_hb_refresh_probe_LIBS := -lnuma -lm -lpthread
$(eval $(call make_prog,hdm_hb_refresh_probe))
TESTS += hdm_hb_refresh_probe
