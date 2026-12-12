/*
 * tests/unit/corner_test.c — the L2 corner vocabulary.
 *
 * NO ROOT, NO FPGA. What is pinned, and why:
 *
 *  - corner_format must emit BIT-FOR-BIT what the historical case_name()
 *    emitted — every recorded corner name in results/ came out of that line,
 *    so a one-character drift orphans every committed CSV.
 *  - corner_parse must round-trip every axis combination corner_format can
 *    emit. The parser is new (only the Python side could parse a corner name
 *    before); the round-trip is what stops the two from drifting apart.
 *  - the machine/display split: machine names never contain RS/LS, display
 *    prose never leaks into a machine name.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "coherence/corner.h"

int main(void)
{
    corner_t c; char buf[64], buf2[64];

    /* the canonical example, every field checked */
    assert(corner_parse("S0.S1_M.S0_R", &c) == 0);
    assert(c.home == LOC_S0 && c.start_node == LOC_S1);
    assert(c.start_state == ST_M && c.op_node == LOC_S0 && c.op == OP_R);
    assert(corner_format(&c, buf, sizeof buf) == 0);
    assert(strcmp(buf, "S0.S1_M.S0_R") == 0);

    /* device / HDM axes use their own spellings: HDM as a home, CXL as a node */
    assert(corner_parse("HDM.CXL_S.S1_W", &c) == 0);
    assert(c.home == LOC_DEV && c.start_node == LOC_DEV);
    assert(c.start_state == ST_S && c.op_node == LOC_S1 && c.op == OP_W);

    /* I corners keep their start-node placeholder — matches every committed CSV */
    assert(corner_parse("S0.S0_I.S0_R", &c) == 0);
    assert(c.start_state == ST_I && c.start_node == LOC_S0);
    assert(corner_format(&c, buf, sizeof buf) == 0);
    assert(strcmp(buf, "S0.S0_I.S0_R") == 0);

    /* S/E prints as SE inside a name (state_tag), as S/E in prose (state_str) */
    assert(strcmp(state_tag(ST_SE), "SE") == 0);
    assert(strcmp(state_str(ST_SE), "S/E") == 0);
    c = (corner_t){ LOC_S1, LOC_S0, ST_SE, LOC_DEV, OP_F };
    assert(corner_format(&c, buf, sizeof buf) == 0);
    assert(strcmp(buf, "S1.S0_SE.CXL_F") == 0);
    assert(parse_state("S/E", &c.start_state) == 0 && c.start_state == ST_SE);

    /* full round trip over every axis combination (3*3*6*3*3 = 486) */
    int n = 0;
    for (int h = 0; h < 3; h++)
        for (int sn = 0; sn < 3; sn++)
            for (int st = 0; st < 6; st++)
                for (int on = 0; on < 3; on++)
                    for (int op = 0; op < 3; op++) {
                        corner_t a = { (loc_e)h, (loc_e)sn, (state_e)st,
                                       (loc_e)on, (op_e)op };
                        corner_t b;
                        assert(corner_format(&a, buf, sizeof buf) == 0);
                        /* format == the historical case_name, always */
                        case_name(buf2, sizeof buf2, a.home, a.start_node,
                                  a.start_state, a.op_node, a.op);
                        assert(strcmp(buf, buf2) == 0);
                        assert(corner_parse(buf, &b) == 0);
                        assert(memcmp(&a, &b, sizeof a) == 0);
                        /* the machine space never contains display names */
                        assert(!strstr(buf, "RS") && !strstr(buf, "LS"));
                        n++;
                    }
    assert(n == 486);

    /* display space: RS/LS prose, never fed back into the machine space */
    assert(corner_parse("S1.S0_E.S1_R", &c) == 0);
    assert(corner_display(&c, buf, sizeof buf) != NULL);
    assert(strstr(buf, "LS") && strstr(buf, "RS"));
    assert(corner_format(&c, buf, sizeof buf) == 0);
    assert(!strstr(buf, "RS") && !strstr(buf, "LS"));

    /* malformed input is an error, never a guess */
    assert(corner_parse("garbage", &c) != 0);
    assert(corner_parse("S0.S1_Z.S0_R", &c) != 0);   /* bad state    */
    assert(corner_parse("S2.S1_M.S0_R", &c) != 0);   /* bad home     */
    assert(corner_parse("S0.S1_M.S0_Q", &c) != 0);   /* bad op       */
    assert(corner_parse("S0.S1_M", &c) != 0);        /* missing axis */
    assert(corner_parse("", &c) != 0);

    /* buffer too small is an error, not a truncation */
    assert(corner_format(&c, buf, 5) == -1);

    printf("corner_test: ALL PASS (486 round trips)\n");
    return 0;
}
