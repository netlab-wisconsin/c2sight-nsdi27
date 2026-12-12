# A wrapper around the original bandwidth actors and L1 HDM trace drain.
PROG_hb_tap_probe_SRCS := src/experiments/hdm_host_bias_tap/hb_tap_probe.c \
    $(BW_LIB_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) $(DEV_HDM_TRACE_SRCS) \
    src/device/compliance_test_algo1a.c $(PLAT_CHA_SAMPLER_SRCS) \
    $(COMPAT_FREQPIN_SRCS) $(PLAT_FULL_SRCS)
PROG_hb_tap_probe_LIBS := -lnuma
$(eval $(call make_prog,hb_tap_probe))
TESTS += hb_tap_probe
