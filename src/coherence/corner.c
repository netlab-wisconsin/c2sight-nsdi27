/**
 * File: src/coherence/corner.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of corner.h. The string tables, case_name() and the four
 *   axis parsers are MOVED VERBATIM from cacheline_state_latency's main.c —
 *   every recorded corner name in results/ and log/ came out of exactly these
 *   lines, so their output is a contract, not a style choice.
 *
 *   corner_parse() / corner_format() / corner_display() are new. The parser
 *   is written against what case_name() emits, and the unit test round-trips
 *   every axis combination through both to prove they cannot drift apart.
 */

#include <stdio.h>
#include <string.h>

#include "coherence/corner.h"

/* ── moved verbatim from main.c ──────────────────────────────────────────── */

const char *state_str(state_e s){
    switch(s){ case ST_I:return "I"; case ST_SE:return "S/E";
               case ST_S:return "S"; case ST_E:return "E";
               case ST_SD:return "Sd"; default:return "M"; }
}
const char *state_tag(state_e s){
    switch(s){ case ST_I:return "I"; case ST_SE:return "SE";
               case ST_S:return "S"; case ST_E:return "E";
               case ST_SD:return "Sd"; default:return "M"; }
}
const char *op_str(op_e o){
    switch(o){ case OP_R:return "R"; case OP_W:return "W"; case OP_F:return "F";
               case OP_FH:return "FH"; default:return "FD"; }
}
const char *home_str(loc_e l){ return l==LOC_S0?"S0":l==LOC_S1?"S1":"HDM"; }
const char *node_str(loc_e l){ return l==LOC_S0?"S0":l==LOC_S1?"S1":"CXL"; }
int is_dev(loc_e l){ return l==LOC_DEV; }

void case_name(char *buf,size_t n,loc_e home,loc_e sn,state_e st,loc_e on,op_e op){
    snprintf(buf,n,"%s.%s_%s.%s_%s",home_str(home),node_str(sn),state_tag(st),node_str(on),op_str(op));
}

int parse_home(const char*s,loc_e*o){ if(!strcmp(s,"S0")){*o=LOC_S0;return 0;} if(!strcmp(s,"S1")){*o=LOC_S1;return 0;} if(!strcmp(s,"HDM")){*o=LOC_DEV;return 0;} return -1; }
int parse_node(const char*s,loc_e*o){ if(!strcmp(s,"S0")){*o=LOC_S0;return 0;} if(!strcmp(s,"S1")){*o=LOC_S1;return 0;} if(!strcmp(s,"CXL")){*o=LOC_DEV;return 0;} return -1; }
int parse_state(const char*s,state_e*o){
    if(!strcmp(s,"I")){*o=ST_I;return 0;}
    if(!strcmp(s,"S/E")||!strcmp(s,"SE")){*o=ST_SE;return 0;}
    if(!strcmp(s,"S")){*o=ST_S;return 0;}
    if(!strcmp(s,"E")){*o=ST_E;return 0;}
    if(!strcmp(s,"M")){*o=ST_M;return 0;}
    if(!strcmp(s,"Sd")){*o=ST_SD;return 0;}   /* Shared on start_node + device co-sharer in S */
    return -1;
}
int parse_op(const char*s,op_e*o){
    if(!strcmp(s,"R")){*o=OP_R;return 0;}
    if(!strcmp(s,"W")){*o=OP_W;return 0;}
    if(!strcmp(s,"F")){*o=OP_F;return 0;}
    if(!strcmp(s,"FH")){*o=OP_FH;return 0;}
    if(!strcmp(s,"FD")){*o=OP_FD;return 0;}
    return -1;
}

/* ── new: the corner_t layer ─────────────────────────────────────────────── */

int corner_format(const corner_t *c, char *buf, size_t n)
{
    if (!c || !buf) return -1;
    char tmp[64];
    case_name(tmp, sizeof tmp, c->home, c->start_node, c->start_state,
              c->op_node, c->op);
    if (strlen(tmp) + 1 > n) return -1;
    memcpy(buf, tmp, strlen(tmp) + 1);
    return 0;
}

/* Split "HOME.NODE_STATE.NODE_OP" on the two dots, then each middle/last part
 * on its LAST '_' — the state tag never contains '_', so the split is
 * unambiguous even though a future tag might. */
int corner_parse(const char *s, corner_t *out)
{
    if (!s || !out) return -1;

    char buf[64];
    if (strlen(s) + 1 > sizeof buf) return -1;
    memcpy(buf, s, strlen(s) + 1);

    char *d1 = strchr(buf, '.');
    if (!d1) return -1;
    *d1 = '\0';
    char *d2 = strchr(d1 + 1, '.');
    if (!d2) return -1;
    *d2 = '\0';

    const char *home_s  = buf;
    char       *start_s = d1 + 1;
    char       *op_s    = d2 + 1;

    char *u1 = strrchr(start_s, '_');
    if (!u1) return -1;
    *u1 = '\0';
    char *u2 = strrchr(op_s, '_');
    if (!u2) return -1;
    *u2 = '\0';

    corner_t c;
    if (parse_home(home_s, &c.home))          return -1;
    if (parse_node(start_s, &c.start_node))   return -1;
    if (parse_state(u1 + 1, &c.start_state))  return -1;
    if (parse_node(op_s, &c.op_node))         return -1;
    if (parse_op(u2 + 1, &c.op))              return -1;

    *out = c;
    return 0;
}

/* Display space only. RS = socket 0, LS = socket 1 (the device's socket). */
static const char *disp_home(loc_e l){ return l==LOC_S0?"RS":l==LOC_S1?"LS":"HDM"; }
static const char *disp_node(loc_e l){ return l==LOC_S0?"RS":l==LOC_S1?"LS":"the device"; }
static const char *disp_op(op_e o){
    switch(o){ case OP_R:return "reads"; case OP_W:return "writes";
               case OP_F:return "flushes";
               case OP_FH:return "flushes its whole host cache";
               default:return "flushes its whole device cache"; }
}

const char *corner_display(const corner_t *c, char *buf, size_t n)
{
    if (!c || !buf) return NULL;
    int k;
    if (c->start_state == ST_I)
        k = snprintf(buf, n, "%s-homed, uncached, %s %s",
                     disp_home(c->home), disp_node(c->op_node), disp_op(c->op));
    else
        k = snprintf(buf, n, "%s-homed, %s holds %s, %s %s",
                     disp_home(c->home), disp_node(c->start_node),
                     state_str(c->start_state),
                     disp_node(c->op_node), disp_op(c->op));
    return (k > 0 && (size_t)k < n) ? buf : NULL;
}
