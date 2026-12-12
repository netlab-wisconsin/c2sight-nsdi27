# Path2 no-holder partial-write/read classification campaign.
P2PWR_D := src/experiments/path2_partial_write_read

PROG_path2_partial_write_read_probe_SRCS := $(P2PWR_D)/path2_partial_write_read_probe.c \
    $(PLAT_FULL_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) src/platform/plat_pmon_imc.c
PROG_path2_partial_write_read_probe_LIBS := -lnuma
$(eval $(call make_prog,path2_partial_write_read_probe))
TESTS += path2_partial_write_read_probe
