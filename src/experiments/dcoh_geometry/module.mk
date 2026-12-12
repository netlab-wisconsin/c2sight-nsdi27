# src/experiments/dcoh_geometry/module.mk -- DCOH host-cache geometry probe.
# Spec: doc/specs/2026-08-24-dcoh-geometry-ds.zh.md
# Plan: doc/specs/2026-08-24-dcoh-geometry-plan.zh.md
# (the program declaration arrives with the probe in Task 3; dg_family.c is
#  linked by tests/unit/module.mk until then)

DG_D := src/experiments/dcoh_geometry

PROG_dcoh_geom_probe_SRCS := $(DG_D)/dcoh_geom_probe.c $(DG_D)/dg_family.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) \
    src/bandwidth/bw_alloc.c
PROG_dcoh_geom_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,dcoh_geom_probe))
TESTS += dcoh_geom_probe
