# src/experiments/osb_upi_bwlat/module.mk
#
# UPI directional pressure x OSB probability bw-lat: does loading UPI in a
# chosen physical DATA DIRECTION make the home CHA stop broadcasting its
# opportunistic snoop ahead of the in-memory directory read, and does the
# directory then become visible in a GDir-miss read but not in a matched
# HitMe-hit read?
# Design spec: doc/specs/2026-08-28-osb-upi-bwlat-ds.zh.md.
#
# HOST-ONLY, and the source list says so: no $(DEV_TGEN_SRCS), no
# $(DEV_HDM_SRCS), no avmm. This experiment never opens the BAR.
#
# NO $(COHERENCE_LS_SRCS). It used to be here for ls_clean_e_batch(), which
# built the clean-E pressure pool. That traffic class was RETIRED on
# 2026-08-29 (ds §3.2): the pressure is now a peer-memory cold read, which
# builds no cache state at all, and the probe's own construction is in
# ou_probe.c. Nothing in this program calls L2 any more, so the bundle -- and
# with it the traffic generator it dragged in as a link dependency -- is gone.
PROG_osb_upi_bwlat_probe_SRCS := \
    src/experiments/osb_upi_bwlat/osb_upi_bwlat_probe.c \
    src/experiments/osb_upi_bwlat/ou_plan.c \
    src/experiments/osb_upi_bwlat/ou_press.c \
    src/experiments/osb_upi_bwlat/ou_pmon.c \
    src/experiments/osb_upi_bwlat/ou_probe.c \
    src/platform/plat_pmon_imc.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS)
PROG_osb_upi_bwlat_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,osb_upi_bwlat_probe))
TESTS += osb_upi_bwlat_probe
