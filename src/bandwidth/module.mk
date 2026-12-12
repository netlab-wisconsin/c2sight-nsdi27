# src/bandwidth/module.mk — the CXL.cache bandwidth harness (Goal 2).
#
# NOT YET MIGRATED to src/experiments/bandwidth/. This directory is owned by a
# separate, active workstream; moving its sources would collide with
# uncommitted work. It therefore still links the compat implementations
# (bw_alloc instead of plat_mem, cha_mon instead of plat_pmon_cha, freqpin
# instead of plat_cpu). Plan Task 4.7 finishes the job; see src/compat/README.md
# for the list of files that die with it.
#
# -mavx2: the host stream kernel uses 256-bit loads/stores to reach DRAM line
# rate with few threads. This box is Sapphire Rapids, so AVX2 is always
# present; the flag is scoped to this directory only.
$(BUILD_DIR)/src/bandwidth/%.o: EXTRA_CFLAGS += -mavx2

BW_LIB_SRCS := \
    src/bandwidth/bw_tgen.c \
    src/bandwidth/bw_alloc.c \
    src/bandwidth/bw_host.c \
    src/bandwidth/bw_coldwin.c \
    $(COMPAT_BW_PMON_SRCS) \
    src/bandwidth/bw_stats.c

PROG_bw_run_SRCS := src/bandwidth/bw_run.c $(BW_LIB_SRCS) \
    $(DEV_TGEN_SRCS) src/device/clst_monitor_host.c \
    src/device/compliance_test_algo1a.c $(DEV_HDM_SRCS) \
    $(PLAT_CHA_SAMPLER_SRCS) $(COMPAT_FREQPIN_SRCS) \
    src/platform/plat_msr.c src/platform/plat_ops.c src/platform/plat_timer.c
PROG_bw_run_LIBS := -lnuma
$(eval $(call make_prog,bw_run))
BINS += bw_run

# Allocator self-test. Root: needs pagemap + mlock + hugetlb.
PROG_bw_alloc_test_SRCS := src/bandwidth/bw_alloc_test.c src/bandwidth/bw_alloc.c
PROG_bw_alloc_test_LIBS := -lnuma
$(eval $(call make_prog,bw_alloc_test))
TESTS += bw_alloc_test

# Trace-pairing / percentile logic. Pure, no root, no FPGA -- part of `check`.
PROG_bw_stats_test_SRCS := src/bandwidth/bw_stats_test.c src/bandwidth/bw_stats.c
$(eval $(call make_prog,bw_stats_test))
TESTS += bw_stats_test

# --repeat-with-setup's two silent traps: merging R armed BSTAT windows (the
# watermarks and the sticky flag do NOT sum) and the host_clean_split setup
# form. Pure logic, no root and no FPGA, but it links the same object set as
# bw_run because bw_setup_valid lives in bw_host.c beside the executor -- which
# is the point: the validator the test pins IS the one the CLI calls.
PROG_bw_repeat_frame_test_SRCS := tests/unit/bw_repeat_frame_test.c \
    $(BW_LIB_SRCS) $(DEV_TGEN_SRCS) src/device/clst_monitor_host.c \
    src/device/compliance_test_algo1a.c $(DEV_HDM_SRCS) \
    $(PLAT_CHA_SAMPLER_SRCS) $(COMPAT_FREQPIN_SRCS) \
    src/platform/plat_msr.c src/platform/plat_ops.c src/platform/plat_timer.c
PROG_bw_repeat_frame_test_LIBS := -lnuma
$(eval $(call make_prog,bw_repeat_frame_test))
TESTS += bw_repeat_frame_test

# The windowed cold loop behind --cold-counter-phase (ds
# 2026-09-11-cold-read-window §8): the phase -> boundary table, the window
# fold, and a real bw_host_stream() cold run on a small heap buffer driven
# through recording hooks. No root, no PMU, no FPGA; the stream half
# self-skips on a CPU without AVX2 / CLFLUSHOPT. Same object set as
# bw_repeat_frame_test, for the same reason.
PROG_bw_coldwin_test_SRCS := tests/unit/bw_coldwin_test.c \
    $(BW_LIB_SRCS) $(DEV_TGEN_SRCS) src/device/clst_monitor_host.c \
    src/device/compliance_test_algo1a.c $(DEV_HDM_SRCS) \
    $(PLAT_CHA_SAMPLER_SRCS) $(COMPAT_FREQPIN_SRCS) \
    src/platform/plat_msr.c src/platform/plat_ops.c src/platform/plat_timer.c
PROG_bw_coldwin_test_LIBS := -lnuma
$(eval $(call make_prog,bw_coldwin_test))
TESTS += bw_coldwin_test
