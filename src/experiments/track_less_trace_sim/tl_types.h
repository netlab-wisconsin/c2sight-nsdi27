/* src/experiments/track_less_trace_sim/tl_types.h — shared vocabulary.
 * ds 2026-09-08-track-less-trace-sim s2: one tick = 1/1024 uncore cycle,
 * uncore fixed at 2.4 GHz. Every name here matches ds s2 / s7 verbatim. */
#ifndef TL_TYPES_H
#define TL_TYPES_H
#include <stdint.h>
#include <stddef.h>

typedef uint64_t tl_tick_t;
#define TL_TICKS_PER_CYCLE 1024ULL
#define TL_UNCORE_HZ       2400000000ULL
#define TL_LINE_BYTES      64u
#define TL_LAT_UNKNOWN     UINT64_MAX      /* evidence=unknown: never 0 */

typedef enum { TL_OP_R = 0, TL_OP_W = 1 } tl_op_t;
typedef enum { TL_POLICY_NC = 0, TL_POLICY_C = 1, TL_POLICY_MIX = 2 } tl_policy_t;
typedef enum { TL_SOCK_LS = 0, TL_SOCK_RS = 1, TL_SOCK_N = 2 } tl_sock_t;
/* device line state (logical cache) */
typedef enum { TL_DST_I = 0, TL_DST_S, TL_DST_E, TL_DST_M } tl_dstate_t;
/* SF entry state: ds s3.2.1 + s_r_insights (stateful SF: S vs E/M-like) */
typedef enum { TL_SF_NONE = 0, TL_SF_S, TL_SF_EM } tl_sfstate_t;
/* in-memory directory state, v1: I (nobody remote/device) or A (device may hold) */
typedef enum { TL_DIR_I = 0, TL_DIR_A } tl_dirstate_t;

typedef enum {
    TL_OPC_RDCURR = 0, TL_OPC_RDSHARED, TL_OPC_RDOWN, TL_OPC_RDOWNNODATA,
    TL_OPC_WOWRINV, TL_OPC_WOWRINVF, TL_OPC_ITOMWR,
    TL_OPC_CLEANEVICT, TL_OPC_CLEANEVICTNODATA, TL_OPC_DIRTYEVICT,
    TL_OPC_SF_RECALL,     /* host-initiated back-invalidation of a device line */
    TL_OPC_LLC_WB,        /* host LLC dirty eviction -> iMC write */
    TL_OPC_N
} tl_opcode_t;
extern const char *const tl_opcode_name[TL_OPC_N];
extern const char *const tl_policy_name[3];
extern const char *const tl_sock_name[TL_SOCK_N];
#endif
