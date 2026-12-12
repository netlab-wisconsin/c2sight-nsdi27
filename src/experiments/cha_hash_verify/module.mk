# src/experiments/cha_hash_verify/module.mk
#
# doc/specs/2026-08-22-cha-hash-verify-ds.zh.md part A: re-verify the measured
# PA->CHA slice hash outside the one 1 GiB window it was fitted in -- every
# window of installed DRAM (A1), random 4 KiB-paged lines predicted before
# they are measured (A2), and the same PA from both sockets (A3).
#
# HOST-ONLY: no BAR, no traffic generator, no target_hdm bit. Needs root for
# the CHA PMU (MSR) and /proc/self/pagemap, and libnuma for the per-node
# allocation. Part B (the set index) is re_addr_map_probe, not this.

PROG_cha_hash_verify_SRCS := src/experiments/cha_hash_verify/cha_hash_verify.c \
                             src/platform/plat_addr_map.c $(PLAT_FULL_SRCS)
PROG_cha_hash_verify_LIBS := -lnuma
$(eval $(call make_prog,cha_hash_verify))
TESTS += cha_hash_verify
