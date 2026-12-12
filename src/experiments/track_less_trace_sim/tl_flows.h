/* tl_flows.h — ds s3.9 flows.json, as a C table (plan D2).  A flow is a node
 * list; a node is a VISIT to one module instance (queued or delay_only)
 * carrying counter/state ACTIONS, or a FORK (start a side branch) / JOIN.
 * The engine walks it; nothing here knows about time.
 *
 * Reading a chain: the node order in the array is NOT the execution order --
 * `next` is.  Side branches are appended after the main chain so the main
 * chain reads top to bottom.
 *
 * Provenance: every flow's `sources` names the breakdown bar it was traced
 * from.  Nodes whose existence or placement is a modelling assumption carry
 * their own `evidence` = "assumed" plus a source, so raw/flows.json shows a
 * reviewer exactly which edges are measured and which are not. */
#ifndef TL_FLOWS_H
#define TL_FLOWS_H
#include "tl_types.h"
#include <stdio.h>

/* TL_N_END is reserved: a branch ends with next = -1, which needs no node. */
typedef enum { TL_N_VISIT = 0, TL_N_FORK, TL_N_JOIN, TL_N_END } tl_nkind_t;
/* WHERE picks the instance at run time from the transaction's (home, cha_req, cha_home, imc) */
typedef enum { TL_W_DEV = 0, TL_W_LINK_D2H, TL_W_LINK_H2D, TL_W_REQ_CHA, TL_W_HOME_CHA, TL_W_HOME_IMC,
               TL_W_UPI_LS2RS, TL_W_UPI_RS2LS,
               TL_W_LS_CHA,    /* device socket's CHA even when home=RS (the SF, and an evicted line's LLC) */
               TL_W_OTHER_CHA, /* the socket that is NOT the home: where an OSB broadcast snoop lands */
               TL_W_N } tl_where_t;
extern const char *const tl_where_name[TL_W_N];

enum {
    A_TOR_ALLOC_REQ = 1u << 0,  A_TOR_FREE_REQ = 1u << 1,  A_TOR_ALLOC_HOME = 1u << 2,  A_TOR_FREE_HOME = 1u << 3,
    A_SF_LOOKUP = 1u << 4,  A_SF_INSERT = 1u << 5,  A_SF_UPDATE = 1u << 6,  A_SF_REMOVE = 1u << 7,
    A_DIR_LOOKUP = 1u << 8, A_DIR_UPDATE = 1u << 9, A_IMC_READ = 1u << 10, A_IMC_WRITE = 1u << 11,
    A_LLC_LOOKUP = 1u << 12, A_LLC_DEPOSIT = 1u << 13, A_LLC_REMOVE = 1u << 14,
    A_DATA_READY = 1u << 15, A_PERM_READY = 1u << 16, A_DEV_COMPLETE = 1u << 17,
    A_DEV_INVALIDATE = 1u << 18,   /* recall reached the device: wait for gen READY, drop the tag */
    A_TOR_ALLOC_IPQ = 1u << 19, A_TOR_FREE_IPQ = 1u << 20,   /* snoop-class entry on the OTHER socket (NC write OSB) */
    A_SF_INSERT_OR_UPDATE = 1u << 21,  /* upgrade path: update if present, insert otherwise */
    A_RSF_LOOKUP = 1u << 22, A_RSF_INSERT = 1u << 23, A_RSF_REMOVE = 1u << 24   /* far home only; counts, no capacity (D9) */
};
#define TL_ACTION_N 25
extern const char *const tl_action_name[TL_ACTION_N];

typedef struct {
    uint8_t kind, where;
    const char *module_id, *operation;   /* VISIT only; looked up in the profile at init */
    uint32_t actions;
    int8_t next;        /* index of the next node on this branch; -1 = branch ends */
    int8_t fork_to;     /* FORK: first node of the side branch (its own chain ends in a JOIN or -1) */
    int8_t join_id;     /* JOIN: both branches arrive at a JOIN with the same id; the second arrival continues at next */
    const char *evidence, *source;
} tl_node_t;

typedef struct {
    const char *flow_id;
    tl_opcode_t opcode; int8_t full_line /* -1 any */, home /* tl_sock_t or -1 any */, llc_hit /* -1 any */;
    const tl_node_t *nodes; int n_nodes;
    const char *completion;   /* human text for flows.json */
    const char *sources;
} tl_flow_t;

const tl_flow_t *tl_flow_match(tl_opcode_t opc, int full_line, tl_sock_t home, int llc_hit);   /* NULL = no flow (gate) */
int  tl_flows_count(void);
const tl_flow_t *tl_flow_at(int i);
int  tl_flows_emit_json(FILE *out);           /* schema_version, flow_id, match, nodes, edges, completion_conditions, sources */
int  tl_flows_validate(void);                 /* every branch ends; every FORK's side reaches a JOIN or -1; every JOIN id has exactly two arrivals; TOR alloc/free paired per class */
#endif
