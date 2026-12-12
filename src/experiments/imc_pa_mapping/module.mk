# src/experiments/imc_pa_mapping/module.mk
#
# Which memory controller does a given PA go to?
# Design spec: doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md.
#
# Links the L0 per-box iMC/M2M reader (the whole point of the experiment), the
# measured PA->CHA slice map plus its hammer (plat_addr_map, via PLAT_WALK_SRCS
# -- cha_pred and the G_CHA cross-check both come from there), the traffic
# generator for the device RdCurr classifier, HDM discovery so the probe can
# REFUSE an HDM node, and the whole L0 set for exp_init and the run-artifact
# contract.
PROG_imc_pa_map_probe_SRCS := \
    src/experiments/imc_pa_mapping/imc_pa_map_probe.c \
    src/experiments/imc_pa_mapping/ipm_class.c \
    src/experiments/imc_pa_mapping/ipm_model.c \
    src/experiments/imc_pa_mapping/ipm_topo.c \
    src/experiments/imc_pa_mapping/ipm_vector.c \
    src/platform/plat_pmon_imc.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_imc_pa_map_probe_LIBS := -lnuma
$(eval $(call make_prog,imc_pa_map_probe))
TESTS += imc_pa_map_probe
