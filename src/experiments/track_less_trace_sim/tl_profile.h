/* tl_profile.h — the two input files of ds s7.3, parsed once, converted to
 * ticks with the rounding recorded, and copied into raw/ so the run carries
 * exactly what it consumed.
 *
 * modules.csv  : one row per (module_id, operation, socket).  Frozen 15-column
 *                schema; the header is compared verbatim, so a reordered or
 *                renamed column is a load error, not a silent mis-read.
 * host_profile.kv : key=value text (D3), the geometry ds s3.2.1 requires. */
#ifndef TL_PROFILE_H
#define TL_PROFILE_H
#include "tl_types.h"
#include "tl_tick.h"
#include "platform/plat_report.h"

#define TL_EV_MEASURED "measured"
#define TL_EV_DERIVED  "derived"
#define TL_EV_ASSUMED  "assumed"
#define TL_EV_UNKNOWN  "unknown"

typedef struct {
    char module_id[32], instance[16], queue_group[32], operation[24];
    uint8_t sock_mask;                 /* bit0 LS, bit1 RS; "LS"/"RS"/"both" in the CSV */
    int  queued;                        /* service_kind: 1 queued, 0 delay_only */
    double latency_value; char latency_unit[8];   /* "ns" | "cycles" */
    uint64_t source_clock_hz;           /* for "cycles"; 0 for ns */
    tl_tick_t latency_ticks;            /* TL_LAT_UNKNOWN when evidence=unknown */
    uint32_t enq_iv_cycles, deq_iv_cycles;        /* queued only; 0 in CSV -> error (ds s7.3) */
    char evidence[12], source_path[192], source_key[128], notes[256];
} tl_mod_row_t;

/* `sources` in host_profile.kv is a semicolon-joined provenance list and runs
 * past 370 characters; a short value silently truncated it mid-word in
 * raw/host_profile.json, which is where ds s7.3 sends a reader for it. */
typedef struct { char key[48]; char val[512]; } tl_kv_t;

typedef struct {
    tl_mod_row_t *rows; size_t n_rows;
    tl_kv_t *kv; size_t n_kv, kv_cap;
    tl_round_t rounding;
    char modules_path[256], host_kv_path[256];
    uint64_t modules_hash, host_kv_hash;          /* FNV-1a 64 of the file bytes */
    char kv_overrides[512];                       /* "k=v;" per tl_profile_kv_set -> manifest */
} tl_profile_t;

/* Returns 0, or -1 with a one-line reason on stderr naming the row/key.
 * Rejects: unknown column set, a queued row with a 0 interval, a delay_only
 * row with a non-empty interval, latency_unit not in {ns,cycles}, evidence not
 * in the four, "cycles" without source_clock_hz, a duplicate (module_id,operation,socket). */
int  tl_profile_load(tl_profile_t *p, const char *modules_csv, const char *host_kv, tl_round_t rounding);
void tl_profile_free(tl_profile_t *p);
const tl_mod_row_t *tl_profile_find(const tl_profile_t *p, const char *module_id, const char *operation, tl_sock_t sock);
const char *tl_profile_kv(const tl_profile_t *p, const char *key);            /* NULL if absent */
int   tl_profile_kv_u64(const tl_profile_t *p, const char *key, uint64_t *out); /* -1 absent/unparsable */
int   tl_profile_kv_set(tl_profile_t *p, const char *key, const char *val);       /* override (CLI / tests); recorded in manifest as kv_overrides */
/* raw/modules.csv (byte copy), raw/host_profile.json (kv -> flat JSON object),
 * raw/parameter_sources.json (one object per row: evidence/source/unit/clock/ticks/rounding). */
int  tl_profile_emit(const tl_profile_t *p, plat_report_t *rep);
uint64_t tl_fnv1a_file(const char *path);     /* 0 on error */
uint64_t tl_fnv1a_bytes(const void *buf, size_t n);
#endif
