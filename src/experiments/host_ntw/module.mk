# Path1/Path2 host non-temporal-write latency probe. It is host-only.
HNTW_D := src/experiments/host_ntw

PROG_host_ntw_probe_SRCS := $(HNTW_D)/host_ntw_probe.c $(PLAT_FULL_SRCS)
PROG_host_ntw_probe_LIBS := -lnuma
$(eval $(call make_prog,host_ntw_probe))
TESTS += host_ntw_probe
