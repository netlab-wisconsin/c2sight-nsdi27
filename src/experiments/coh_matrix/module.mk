# src/experiments/coh_matrix/module.mk — the 5-axis coherence matrix.
#
# coh_runner drives ONE cell (ORDERING.DIRECTION.HOST_VAR.DEV_VAR.ORIGIN) from
# buffer allocation to report, in one process, so the CLST filter, the CHA
# sampler and the FPGA driver all share one address space and one PA.
# python/coh_matrix.py spawns one of these per cell.

PROG_coh_runner_SRCS := src/experiments/coh_matrix/coh_runner.c \
                        $(COH_CELL_CLST_SRCS) \
                        $(PLAT_CHA_SAMPLER_SRCS) src/platform/plat_msr.c
PROG_coh_runner_LIBS := -lnuma
$(eval $(call make_prog,coh_runner))
BINS += coh_runner
