# tests/calibration/module.mk — instrument calibration, not experiments.
#
# These answer "what does this instrument actually measure?", and their answer
# is meant to be RECORDED (in a header constant, in README.md) rather than
# re-measured every time. Re-run one only when the hardware or the bitstream
# changes. See tests/calibration/README.md for the settled answers.

PROG_pld_clock_calib_SRCS := tests/calibration/pld_clock_calib.c \
    src/device/clst_monitor_host.c $(DEV_AVMM_SRCS) src/platform/plat_timer.c
PROG_pld_clock_calib_LIBS := -lm
$(eval $(call make_prog,pld_clock_calib))
TESTS += pld_clock_calib

PROG_snoop_resp_bin_probe_SRCS := tests/calibration/snoop_resp_bin_probe.c \
    $(PLAT_CORE_SRCS) src/platform/plat_cpu.c $(PLAT_STATS_SRCS)
PROG_snoop_resp_bin_probe_LIBS := -lnuma
$(eval $(call make_prog,snoop_resp_bin_probe))
TESTS += snoop_resp_bin_probe

# tl_anchor_test -- gate 9 of the offline C model: at a rate low enough that
# nothing queues, does the model reproduce the eight measured single-operation
# device corners?  Reads the frozen v1_dcoh profile and the breakdown numbers;
# needs NO hardware, but it is a calibration, not a unit test, so it stays out
# of `make check` and its table goes into the results document.
PROG_tl_anchor_test_SRCS := tests/calibration/tl_anchor_test.c \
    $(TL_CORE_SRCS) $(TL_TEST_DEPS)
PROG_tl_anchor_test_LIBS := -lnuma -lm -lzstd
$(eval $(call make_prog,tl_anchor_test))
TESTS += tl_anchor_test
