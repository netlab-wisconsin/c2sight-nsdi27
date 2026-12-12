# src/experiments/hitme_s1_batch/module.mk
#
# S1-home HitMe A-entry batch bw-lat: how does the added latency of one
# S1-local ownership write move as A-entry ALLOCATION, and separately LOOKUP,
# pressure rises on the same socket-1 home CHA -- for an S1 core (`IntraC`)
# and for the S1-attached CXL device (`IntraCD`)?
# Design spec: doc/specs/2026-08-28-hitme-bwlat-s1-batch-ds.zh.md.
#
# hb_pool.c comes from the v1 directory on purpose: the PA -> iMC GF(2) table
# and the CHA controller-reachability halves are MEASURED constants
# (imc_pa_mapping), and a second copy is a second thing that can drift.
# Nothing else of v1 is reused -- its asynchronous turnover generator cannot
# express this experiment's barriered actions (ds section 8).
PROG_hitme_s1_batch_probe_SRCS := \
    src/experiments/hitme_s1_batch/hitme_s1_batch_probe.c \
    src/experiments/hitme_s1_batch/hs_plan.c \
    src/experiments/hitme_s1_batch/hs_pool.c \
    src/experiments/hitme_s1_batch/hs_batch.c \
    src/experiments/hitme_s1_batch/hs_probe.c \
    src/experiments/hitme_bwlat/hb_pool.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_hitme_s1_batch_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,hitme_s1_batch_probe))
TESTS += hitme_s1_batch_probe
