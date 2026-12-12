# src/experiments/device_flush/module.mk — the IP's three flush operations.
#
# flush_walk_probe measures the two WHOLE-CACHE flushes (IP UG §2.2.2.2 p18-19),
# which no tool in this tree had ever issued: latency of the DCOH's own cache
# walk versus the number of resident lines. Intercept = the empty walk, slope =
# the per-line eviction cost. The per-LINE flush (--op F) is not here: it is
# bin/cacheline_state_latency's job and needs no new code.
#
# Two dependencies outside the four layers, both deliberate:
#   $(COHERENCE_CORNER_SRCS)  L2 — the corner vocabulary owns op_str/parse_op and
#                             case_name(), so the CSV's `case` column is built by
#                             the same code that named every other corner in
#                             results/ instead of a second snprintf here.
#   src/bandwidth/bw_alloc.c  the PA-contiguous hugepage allocator AND the
#                             node-PA-window proof (bw_buf_pa_{within,outside}_node)
#                             that derives target_hdm from where the buffer
#                             demonstrably is. plat_mem cannot express either;
#                             bw_alloc is the only reviewed implementation, so
#                             this probe links it rather than growing a third.
#   src/bandwidth/bw_pmon.c   only for bw_imc_open/read/close, the --imc CAS
#                             witness. It pulls in no CHA sampler state.
#
# $(sort) inside make_prog deduplicates, so naming a file that a bundle already
# carries (avmm.c, plat_ops.c, ...) is safe.

DEVFLUSH_D := src/experiments/device_flush

PROG_flush_walk_probe_SRCS := $(DEVFLUSH_D)/flush_walk_probe.c \
    $(PLAT_FULL_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) \
    $(COHERENCE_CORNER_SRCS) \
    src/bandwidth/bw_alloc.c $(COMPAT_BW_PMON_SRCS)
PROG_flush_walk_probe_LIBS := -lnuma
$(eval $(call make_prog,flush_walk_probe))
TESTS += flush_walk_probe
