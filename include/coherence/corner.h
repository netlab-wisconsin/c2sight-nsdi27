/**
 * File: include/coherence/corner.h
 * Author: Peichen Guo
 * Description:
 *   L2: the 5-axis corner vocabulary — the names of everything this project
 *   measures. A corner is `home . start_node _ start_state . op_node _ op`,
 *   e.g. `S0.S1_M.S0_R`: a socket-0-homed line, held Modified by socket 1,
 *   read from socket 0.
 *
 *   TWO naming spaces, never mixed:
 *
 *     MACHINE   s0 / s1 / S0 / S1 / CXL / HDM — corner_format(), case_name(),
 *               CSV columns, CLI flags, stdout. Anything a script parses.
 *               NEVER changes: renaming it would break every committed CSV in
 *               results/ and every analysis script at once, for zero gain.
 *     DISPLAY   RS / LS — corner_display() only: chart text and doc prose.
 *               RS = remote socket (socket 0); LS = local socket (socket 1,
 *               the one the CXL device attaches to).
 *
 *   The enums, their VALUES and every string below are moved verbatim from
 *   cacheline_state_latency (they are the contract behind every recorded
 *   corner name). The additions are corner_t, corner_parse(), corner_format()
 *   and corner_display() — before this header, only the Python side could
 *   parse a full corner string.
 *
 *   Deviations from the refactor plan's sketch of this header, both because
 *   the sketch contradicted the recorded data:
 *     - there is no "NONE" node axis. An I corner carries a real start_node
 *       placeholder in every committed CSV (`S0.S0_I.S0_R`), and HDM I
 *       corners genuinely vary it — so corner_parse() keeps the axis.
 *     - the short I display form (`I_R`) is a RENDER-layer convention
 *       (project_i_corner_naming); corner_parse() accepts only the canonical
 *       full form.
 */

#ifndef COHERENCE_CORNER_H
#define COHERENCE_CORNER_H

#include <stddef.h>

/* The axes. Values are load-bearing: --s-construct and the CSV corner names
 * were recorded against them. */
typedef enum { LOC_S0=0, LOC_S1=1, LOC_DEV=2 } loc_e;
typedef enum { ST_I=0, ST_SE=1, ST_M=2, ST_S=3, ST_E=4, ST_SD=5 } state_e;
/* F/FH/FD are the IP's three extended flush operations (IP UG §2.2.2.2 p18-19):
 *   F  = Flush Single DCOH Cache Line   (awuser 0x4) — per-address
 *   FH = Flush Entire DCOH Host Cache   (awuser 0x5) — the whole host-memory
 *                                        partition; carries no address
 *   FD = Flush Entire DCOH Device Cache (awuser 0x6) — the whole HDM cache;
 *                                        carries no address, Type 2 only
 * FH/FD have no per-line address, so a corner naming them describes the cache
 * they walk, not a line; the resident-line count is a separate CSV column. */
typedef enum { OP_R=0, OP_W=1, OP_F=2, OP_FH=3, OP_FD=4 } op_e;

typedef struct {
    loc_e   home;         /* S0 / S1 / HDM (LOC_DEV)          */
    loc_e   start_node;   /* who establishes the start state  */
    state_e start_state;
    loc_e   op_node;      /* who performs the measured op     */
    op_e    op;
} corner_t;

/* ── axis strings (machine space) ────────────────────────────────────────── */
const char *state_str(state_e s);   /* "I" "S/E" "S" "E" "Sd" "M" — prose/CSV columns */
const char *state_tag(state_e s);   /* "I" "SE"  "S" "E" "Sd" "M" — corner-name segment */
const char *op_str   (op_e o);      /* "R" "W" "F" "FH" "FD"                             */
const char *home_str (loc_e l);     /* "S0" "S1" "HDM"                                   */
const char *node_str (loc_e l);     /* "S0" "S1" "CXL"                                   */
int         is_dev   (loc_e l);

/* ── axis parsers (exact machine tokens; -1 on anything else) ────────────── */
int parse_home (const char *s, loc_e   *o);   /* S0 | S1 | HDM             */
int parse_node (const char *s, loc_e   *o);   /* S0 | S1 | CXL             */
int parse_state(const char *s, state_e *o);   /* I | S/E | SE | S | E | M | Sd */
int parse_op   (const char *s, op_e    *o);   /* R | W | F | FH | FD       */

/* ── the corner name ─────────────────────────────────────────────────────── */

/* The historical axes-form formatter ("%s.%s_%s.%s_%s"). Every recorded corner
 * name came out of this line. */
void case_name(char *buf, size_t n,
               loc_e home, loc_e sn, state_e st, loc_e on, op_e op);

/* corner_t in, canonical machine name out ("S0.S1_M.S0_R"). Returns 0, or -1
 * if @buf is too small. Output is bit-for-bit what case_name() produces. */
int corner_format(const corner_t *c, char *buf, size_t n);

/* Canonical machine name in, corner_t out. Accepts exactly what
 * corner_format() emits (the "S/E" state prints as "SE" in a name and parses
 * back from it). Returns 0, or -1 on anything malformed. */
int corner_parse(const char *s, corner_t *out);

/* Prose form for chart text and docs, display space: "RS", "LS", and the
 * device spelled out. E.g. "LS-homed, RS holds M, RS reads".
 * Returns @buf, or NULL if it is too small. NEVER use this in a CSV column,
 * a CLI value, or stdout a script parses. */
const char *corner_display(const corner_t *c, char *buf, size_t n);

#endif /* COHERENCE_CORNER_H */
