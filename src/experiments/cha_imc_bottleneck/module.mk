# src/experiments/cha_imc_bottleneck/module.mk
#
# Qualitative CHA-vs-IMC bottleneck localisation.  The sources below are the
# migrated schema-2 InterC implementation; schema-3 four-path work is planned.
# Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md
# Execution plan: doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md
#
# Why each non-layer dependency is on the line:
#   hi_chain.c        the blocked-random chase-chain builder over an address
#                     LIST, and the clflushopt shim's `hi_flush_opt` definition.
#                     There is one implementation of both in this repo and it
#                     lives there; a second copy is how the two experiments'
#                     chains would drift apart.
#   ipm_class.c       the HOST arm of the PA->imc_box classifier. The pool
#                     builder has to re-measure one seed per physical window
#                     (ds 3.1), and this is the classifier the mapping spec
#                     defines. ipm_vector.c is its purity/dominant arithmetic.
#   ipm_topo.c        boot id, SNC mode and the NUMA<->socket map, which are
#                     what `mapping_epoch` is built from.
#   plat_pmon_imc.c   the per-box iMC/M2M reader. It is NOT in PLAT_FULL_SRCS.
#   DEV_TGEN_SRCS     ipm_class.h carries a tgen_handle_t field for its DEVICE
#                     arm. This experiment is host-only (ds 9) and never opens
#                     the BAR -- it passes actor = IPM_ACT_HOST and tg = NULL --
#                     but the translation unit still has to link.
#   PLAT_WALK_SRCS    plat_addr_map: the measured PA->CHA table plus the
#                     per-line hammer both the pool build and its cross-check
#                     need.
GDD_D := src/experiments/cha_imc_bottleneck
PROG_cha_imc_bottleneck_probe_SRCS := \
    $(GDD_D)/cha_imc_bottleneck_probe.c \
    $(GDD_D)/gd_map.c \
    $(GDD_D)/gd_plan.c \
    $(GDD_D)/gd_pmon.c \
    $(GDD_D)/gd_pool.c \
    $(GDD_D)/gd_press.c \
    $(GDD_D)/gd_probe.c \
    src/experiments/home_interference/hi_chain.c \
    src/experiments/imc_pa_mapping/ipm_class.c \
    src/experiments/imc_pa_mapping/ipm_topo.c \
    src/experiments/imc_pa_mapping/ipm_vector.c \
    src/platform/plat_pmon_imc.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) $(DEV_TGEN_SRCS)
PROG_cha_imc_bottleneck_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,cha_imc_bottleneck_probe))
TESTS += cha_imc_bottleneck_probe
