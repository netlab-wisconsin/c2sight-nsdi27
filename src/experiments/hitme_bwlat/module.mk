# src/experiments/hitme_bwlat/module.mk
#
# HitMe bw-lat: how does the added latency of a HitMe HIT on a fixed S0 home
# CHA move as the rate of real HitMe hits on that CHA rises, for an S1 host
# core and for the CXL device?
# Design spec: doc/specs/2026-08-27-hitme-bwlat-ds.zh.md.
#
# Links the measured PA->CHA slice map plus its hammer (plat_addr_map, via
# PLAT_WALK_SRCS -- the pool selector and the G_CHA cross-check both come from
# there), the traffic generator for the InterCD device probe, HDM discovery so
# a caller can tell an HDM node apart from host DRAM, and the whole L0 set for
# exp_init and the run-artifact contract. -lm is for the short-bin CV.
PROG_hitme_bwlat_probe_SRCS := \
    src/experiments/hitme_bwlat/hitme_bwlat_probe.c \
    src/experiments/hitme_bwlat/hb_plan.c \
    src/experiments/hitme_bwlat/hb_pool.c \
    src/experiments/hitme_bwlat/hb_press.c \
    src/experiments/hitme_bwlat/hb_actor.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_hitme_bwlat_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,hitme_bwlat_probe))
TESTS += hitme_bwlat_probe
