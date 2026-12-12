# src/tools/module.mk — operational tools, not experiments.
#
# Nothing here produces measurement data. These are the diagnostic and
# operating entry points: dump config space, drive the traffic generator by
# hand, run a monitor. Keeping them out of src/experiments/ is what makes
# "everything under experiments/ is an experiment" a true statement.
#
# See src/tools/README.md for what each one does and what it needs.

PROG_cxl_dvsec_dump_SRCS := src/tools/cxl_dvsec_dump.c src/tools/dvsec.c
$(eval $(call make_prog,cxl_dvsec_dump))
BINS += cxl_dvsec_dump

PROG_pmon_dvsec_dump_SRCS := src/tools/pmon_dvsec_dump.c src/tools/pmon_dvsec.c \
                             src/tools/dvsec.c
$(eval $(call make_prog,pmon_dvsec_dump))
BINS += pmon_dvsec_dump

PROG_run_algo1a_SRCS := src/tools/run_algo1a.c src/device/compliance_test_algo1a.c
$(eval $(call make_prog,run_algo1a))
BINS += run_algo1a

PROG_clst_monitor_SRCS := src/tools/clst_monitor_main.c $(DEV_CLST_SRCS)
$(eval $(call make_prog,clst_monitor))
BINS += clst_monitor

# The L0 free-running sampler (plat_pmon_sampler), not plat_pmon_cha: this tool
# wants a timeline it does not bracket, which is exactly what that module is for.
PROG_cha_monitor_SRCS := src/tools/cha_monitor_main.c $(PLAT_CHA_SAMPLER_SRCS) \
                         src/platform/plat_msr.c
$(eval $(call make_prog,cha_monitor))
BINS += cha_monitor

# The partial-write capability probe. READ-ONLY: four BAR reads per bank, no
# writes, no task. It is the first thing to run after loading a new bitstream,
# and the only way to tell a full-line image from a partial-write one before a
# run produces numbers under the wrong opcode name.
PROG_tgen_pw_probe_SRCS := src/tools/tgen_pw_probe.c $(DEV_TGEN_SRCS)
$(eval $(call make_prog,tgen_pw_probe))
BINS += tgen_pw_probe

PROG_tgen_run_SRCS := src/tools/tgen_run.c $(DEV_TGEN_SRCS)
$(eval $(call make_prog,tgen_run))
BINS += tgen_run

# The CHA sieve (doc/specs/done/2026-08-21-cha-sieve-ds.zh.md). Produces a pool
# file, not measurement data -- the twin experiment reads it as input, which
# is why the pipeline is a tool and the thing that measures with it is not.
# Links the whole L0 set (exp_init), the sieve (L2), the traffic generator and
# the CLST monitor (L1: the device holder and its oracle).
PROG_cha_sieve_SRCS := src/tools/cha_sieve_tool.c $(PLAT_FULL_SRCS) \
                       $(COHERENCE_SIEVE_SRCS) $(DEV_CLST_SRCS) \
                       $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_cha_sieve_LIBS := -lnuma
$(eval $(call make_prog,cha_sieve))
BINS += cha_sieve
