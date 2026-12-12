# src/experiments/device_tracking/module.mk — how the HOST tracks the DEVICE.
#
# The T1-T7 probe series behind doc/opened_issues/s_r_insights.md: is a
# device-cached host-memory line registered in the home in-memory directory,
# in the device socket's CHA snoop filter, or both? See README.md.

DEVTRK_D := src/experiments/device_tracking

# The L0 set EVERY probe here needs after the C3 R1-R4 migration. Local rather
# than in src/layers.mk because only this directory uses exactly this set, and
# it is deliberately NOT $(PLAT_FULL_SRCS): that bundle also drags in exp.c /
# plat_report.c / plat_preflight.c, which R5 leaves out of scope here.
#   plat_cpu    pin + P-state ramp + prefetcher control       (R2)
#   plat_msr    open_msr_fd / read_msr / write_msr — needed by plat_cpu and
#               plat_pmon_cha, and directly by cha_hash_probe's own shutter
#   plat_ops    host_load_cacheable, used by plat_cpu's ramp
#   plat_timer  host_tsc_* / host_timer_calibrate, likewise
# The per-probe extras are listed at each program below, so it stays visible
# which probe uses which module:
#   plat_mem       (R3) sf_dir_fingerprint, t3_snoop_source, stale_bit_probe
#   plat_stats     (R1) t3_snoop_source, sf_flush_target_probe
#   plat_cli       (R2) sf_dir_fingerprint, t3_snoop_source — the FIRE gate
#   plat_pmon_cha  (R4) sf_flush_target_probe, cha_hash_probe
# $(sort) in make_prog DEDUPLICATES, so naming a file another bundle already
# carries (plat_ops/plat_timer are in $(COH_CELL_SRCS)) is safe.
DEVTRK_L0_SRCS := \
    src/platform/plat_cpu.c \
    src/platform/plat_msr.c \
    src/platform/plat_ops.c \
    src/platform/plat_timer.c

PROG_sf_dir_fingerprint_SRCS := $(DEVTRK_D)/sf_dir_fingerprint.c \
    $(DEVTRK_L0_SRCS) src/platform/plat_mem.c src/platform/plat_cli.c \
    $(DEV_TGEN_SRCS)
PROG_sf_dir_fingerprint_LIBS := -lnuma
$(eval $(call make_prog,sf_dir_fingerprint))
TESTS += sf_dir_fingerprint

PROG_t3_snoop_source_SRCS := $(DEVTRK_D)/t3_snoop_source.c \
    $(DEVTRK_L0_SRCS) src/platform/plat_mem.c $(PLAT_STATS_SRCS) \
    src/platform/plat_cli.c $(DEV_TGEN_SRCS)
PROG_t3_snoop_source_LIBS := -lnuma
$(eval $(call make_prog,t3_snoop_source))
TESTS += t3_snoop_source

PROG_stale_bit_probe_SRCS := $(DEVTRK_D)/stale_bit_probe.c \
    $(DEVTRK_L0_SRCS) src/platform/plat_mem.c $(COH_CELL_CLST_SRCS)
PROG_stale_bit_probe_LIBS := -lnuma
$(eval $(call make_prog,stale_bit_probe))
TESTS += stale_bit_probe

PROG_sf_flush_target_probe_SRCS := $(DEVTRK_D)/sf_flush_target_probe.c \
    $(DEVTRK_L0_SRCS) $(PLAT_STATS_SRCS) src/platform/plat_pmon_cha.c \
    $(COH_CELL_CLST_SRCS)
PROG_sf_flush_target_probe_LIBS := -lnuma
$(eval $(call make_prog,sf_flush_target_probe))
TESTS += sf_flush_target_probe

PROG_cha_hash_probe_SRCS := $(DEVTRK_D)/cha_hash_probe.c \
    $(DEVTRK_L0_SRCS) src/platform/plat_pmon_cha.c $(COH_CELL_CLST_SRCS)
PROG_cha_hash_probe_LIBS := -lnuma
$(eval $(call make_prog,cha_hash_probe))
TESTS += cha_hash_probe
