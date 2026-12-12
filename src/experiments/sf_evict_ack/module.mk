# src/experiments/sf_evict_ack/module.mk
#
# Is the SF back-invalidation on the inserter's critical path?
# Design spec: doc/specs/done/2026-08-21-sf-evict-ack-ds.zh.md (v2).
#
# Links the sieve (L2) for the enumerate + hammer-verify pair that builds the
# congruent pool, the hold pool (L2) for the helper cores that fill the set,
# the traffic generator and the CLST monitor (L1) for the device holder and
# its per-line oracle, and the whole L0 set for exp_init / the run-artifact
# contract. plat_addr_map comes in with the sieve bundle.
PROG_sf_evict_ack_probe_SRCS := \
    src/experiments/sf_evict_ack/sf_evict_ack_probe.c \
    src/experiments/sf_evict_ack/sfa_reduce.c \
    $(PLAT_FULL_SRCS) $(COHERENCE_SIEVE_SRCS) $(COHERENCE_HOLD_SRCS) \
    $(DEV_CLST_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_sf_evict_ack_probe_LIBS := -lnuma
$(eval $(call make_prog,sf_evict_ack_probe))
TESTS += sf_evict_ack_probe
