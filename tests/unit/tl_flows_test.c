/* tl_flows_test.c — the v1 flow table (plan Task 11).
 *
 * The table IS the model's coherence path, so this test pins the counts a
 * reader would otherwise have to re-derive from the breakdown figure: how many
 * TOR entries a flow books, how many SF / directory / iMC operations it costs,
 * and which structural rules (D8, D9, D10) hold on every chain.
 *
 * `--dump` prints raw/flows.json to stdout, for the author review the plan
 * puts between Task 11 and Task 12. */
#undef NDEBUG
#include <stdio.h>
#include <string.h>
#include "tl_flows.h"
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)

static uint32_t all_actions(const tl_flow_t *f)
{
    uint32_t a = 0;
    for (int i = 0; i < f->n_nodes; i++) a |= f->nodes[i].actions;
    return a;
}
static int count_action(const tl_flow_t *f, uint32_t bit)
{
    int n = 0;
    for (int i = 0; i < f->n_nodes; i++) n += !!(f->nodes[i].actions & bit);
    return n;
}
static int count_where(const tl_flow_t *f, int lo, int hi)
{
    int n = 0;
    for (int i = 0; i < f->n_nodes; i++)
        n += (f->nodes[i].kind == TL_N_VISIT && f->nodes[i].where >= lo && f->nodes[i].where <= hi);
    return n;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--dump")) return tl_flows_emit_json(stdout);

    CHECK(tl_flows_validate() == 0, "table validates");

    /* every (opcode, home) the policy can emit has a flow */
    static const tl_opcode_t need[] = { TL_OPC_RDCURR, TL_OPC_RDSHARED, TL_OPC_RDOWN, TL_OPC_RDOWNNODATA,
                                        TL_OPC_WOWRINV, TL_OPC_WOWRINVF, TL_OPC_ITOMWR,
                                        TL_OPC_CLEANEVICT, TL_OPC_CLEANEVICTNODATA, TL_OPC_DIRTYEVICT,
                                        TL_OPC_SF_RECALL, TL_OPC_LLC_WB };
    for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
        for (int home = 0; home < 2; home++) {
            CHECK(tl_flow_match(need[i], 1, (tl_sock_t)home, 0) != NULL, "flow exists for every opcode x home");
            CHECK(tl_flow_match(need[i], 0, (tl_sock_t)home, 1) != NULL, "and for partial / LLC-hit too");
        }
    /* every flow the table declares is reachable through the matcher */
    for (int i = 0; i < tl_flows_count(); i++) {
        const tl_flow_t *f = tl_flow_at(i);
        CHECK(f && f->flow_id && f->n_nodes > 0, "flow_at");
    }

    const tl_flow_t *f = tl_flow_match(TL_OPC_RDSHARED, 1, TL_SOCK_LS, 0);
    CHECK(!strcmp(f->flow_id, "rdshared_near"), "id");
    CHECK(count_action(f, A_TOR_ALLOC_REQ) == 1 && count_action(f, A_TOR_FREE_REQ) == 1, "one req TOR pair");
    CHECK(!(all_actions(f) & (A_TOR_ALLOC_HOME | A_TOR_FREE_HOME)), "near home: no second tracker");
    CHECK(count_action(f, A_SF_LOOKUP) == 1 && count_action(f, A_SF_INSERT) == 1 &&
          count_action(f, A_LLC_LOOKUP) == 1 && count_action(f, A_DIR_LOOKUP) == 1 &&
          count_action(f, A_IMC_READ) == 1,
          "counts: 1 sf lookup, 1 insert, 1 llc lookup, 1 dir lookup, 1 imc read");
    CHECK(count_action(f, A_DIR_UPDATE) == 0 && count_action(f, A_IMC_WRITE) == 0,
          "D8 at flow level: no fill node writes the directory (the far E/M write is the engine switch)");
    CHECK(count_action(f, A_TOR_ALLOC_IPQ) == 1 && count_action(f, A_TOR_FREE_IPQ) == 1,
          "tl_smoke E1: the near home OSBs every request -> one IPQ pair on the other socket");
    CHECK((all_actions(f) & (A_DATA_READY | A_PERM_READY)) == (A_DATA_READY | A_PERM_READY),
          "completes with data + permission");

    /* D9: the LLC-hit variant skips the memory read and returns the data with comp */
    const tl_flow_t *h = tl_flow_match(TL_OPC_RDSHARED, 1, TL_SOCK_LS, 1);
    CHECK(h && strcmp(h->flow_id, f->flow_id) && count_action(h, A_IMC_READ) == 0 &&
          count_action(h, A_DIR_LOOKUP) == 0 && count_action(h, A_LLC_LOOKUP) == 1, "llchit variant");
    CHECK(count_action(h, A_SF_INSERT) == 1 && count_action(h, A_TOR_ALLOC_REQ) == 1, "llchit still tracks");

    /* the far flow has both trackers and a UPI crossing each way */
    f = tl_flow_match(TL_OPC_RDSHARED, 1, TL_SOCK_RS, 0);
    CHECK(count_action(f, A_TOR_ALLOC_HOME) == 1 && count_action(f, A_TOR_FREE_HOME) == 1, "far: home tracker pair");
    CHECK(count_action(f, A_RSF_LOOKUP) == 1 && count_action(f, A_RSF_INSERT) == 1 &&
          count_action(f, A_LLC_LOOKUP) == 2,
          "far: RSF lookup+insert at the home, an LLC lookup on each socket (D9)");
    CHECK(count_where(f, TL_W_UPI_LS2RS, TL_W_UPI_RS2LS) == 2, "two UPI crossings");
    CHECK(count_action(f, A_DIR_UPDATE) == 0, "D8 holds on the far fill too");

    /* tl_smoke A4 (2026-09-08): the near no-data grant reads neither the directory nor memory */
    f = tl_flow_match(TL_OPC_RDOWNNODATA, 1, TL_SOCK_LS, 0);
    CHECK(!strcmp(f->flow_id, "rdownnodata_near") && count_action(f, A_DIR_LOOKUP) == 0 &&
          count_action(f, A_IMC_READ) == 0 && count_action(f, A_IMC_WRITE) == 0,
          "rdownnodata_near: no directory read, no memory read, no memory write");
    CHECK(count_action(f, A_TOR_ALLOC_IPQ) == 1 && count_action(f, A_TOR_FREE_IPQ) == 1 &&
          count_action(f, A_SF_INSERT_OR_UPDATE) == 1 && count_action(f, A_LLC_LOOKUP) == 1,
          "rdownnodata_near: the OSB snoop, the SF insert-or-update, one LLC lookup");
    CHECK((all_actions(f) & A_PERM_READY) && !(all_actions(f) & A_DATA_READY), "permission, no data");

    /* NC read: lookups yes, insert no, install no */
    f = tl_flow_match(TL_OPC_RDCURR, 1, TL_SOCK_LS, 0);
    CHECK(count_action(f, A_SF_LOOKUP) == 1 && count_action(f, A_SF_INSERT) == 0 &&
          count_action(f, A_DIR_UPDATE) == 0, "RdCurr leaves no tracking");
    CHECK(count_action(f, A_TOR_ALLOC_IPQ) == 1, "RdCurr near is OSB'd too (tl_smoke A1)");
    CHECK(!(all_actions(f) & A_PERM_READY) && (all_actions(f) & A_DATA_READY), "RdCurr returns data only");
    f = tl_flow_match(TL_OPC_RDCURR, 1, TL_SOCK_RS, 0);
    CHECK(count_action(f, A_RSF_LOOKUP) == 1 && count_action(f, A_RSF_INSERT) == 0,
          "a far RdCurr looks the RSF up and inserts nothing");

    /* NC full write: one imc write, one dir update, NO dir lookup (NT-like), ipq pair on the other socket */
    f = tl_flow_match(TL_OPC_WOWRINVF, 1, TL_SOCK_LS, 0);
    CHECK(count_action(f, A_IMC_WRITE) == 1 && count_action(f, A_DIR_UPDATE) == 1 &&
          count_action(f, A_DIR_LOOKUP) == 0, "WOWrInvF counts");
    CHECK(count_action(f, A_TOR_ALLOC_IPQ) == 1 && count_action(f, A_TOR_FREE_IPQ) == 1,
          "OSB snoop books an IPQ entry on the other socket");
    CHECK(all_actions(f) & A_DEV_COMPLETE, "NC write completes at the device-visible point");
    CHECK(count_action(f, A_IMC_READ) == 0, "a full-line NC write reads nothing");

    /* partial NC write adds exactly one imc read (D10) */
    const tl_flow_t *g = tl_flow_match(TL_OPC_WOWRINV, 0, TL_SOCK_LS, 0);
    CHECK(count_action(g, A_IMC_READ) == 1 && count_action(g, A_IMC_WRITE) == 1, "WOWrInv = WOWrInvF + RMW read");
    CHECK(g->n_nodes == f->n_nodes + 1, "the RMW read is the ONLY added node");

    /* the far NC write has two home visits and no OSB snoop (the drawn p4 chain) */
    f = tl_flow_match(TL_OPC_WOWRINVF, 1, TL_SOCK_RS, 0);
    CHECK(count_action(f, A_TOR_ALLOC_IPQ) == 0, "far NC write: the upi|tor|upi legs go to the HOME, not a snoop");
    CHECK(count_action(f, A_TOR_ALLOC_HOME) == 1 && count_action(f, A_TOR_FREE_HOME) == 1, "far: home tracker pair");
    CHECK(count_where(f, TL_W_UPI_LS2RS, TL_W_UPI_RS2LS) == 4, "four UPI crossings on the far NC write");

    /* recall: invalidates the device, removes the SF entry, deposits dirty data in the LS LLC (near) */
    f = tl_flow_match(TL_OPC_SF_RECALL, 1, TL_SOCK_LS, 0);
    CHECK(count_action(f, A_DEV_INVALIDATE) == 1 && count_action(f, A_SF_REMOVE) == 1 &&
          count_action(f, A_SF_INSERT) == 0, "recall shape");
    CHECK(count_action(f, A_TOR_ALLOC_IPQ) == 1 && count_action(f, A_TOR_FREE_IPQ) == 1, "recall is an IPQ-class entry");

    /* every eviction removes exactly one SF entry and inserts none */
    static const tl_opcode_t evict[] = { TL_OPC_CLEANEVICT, TL_OPC_CLEANEVICTNODATA, TL_OPC_DIRTYEVICT };
    for (size_t i = 0; i < sizeof evict / sizeof evict[0]; i++)
        for (int home = 0; home < 2; home++) {
            const tl_flow_t *e = tl_flow_match(evict[i], 1, (tl_sock_t)home, 0);
            CHECK(count_action(e, A_SF_REMOVE) == 1 && count_action(e, A_SF_INSERT) == 0, "eviction removes one SF entry");
            CHECK(count_action(e, A_TOR_ALLOC_REQ) == 1, "an eviction books its own tracker, not the fill's");
            if (home == TL_SOCK_RS)
                CHECK(count_action(e, A_RSF_REMOVE) == 1, "a far eviction removes the RSF entry its fill created");
        }
    /* S victim leaves nothing behind; E and M victims deposit */
    CHECK(count_action(tl_flow_match(TL_OPC_CLEANEVICTNODATA, 1, TL_SOCK_LS, 0), A_LLC_DEPOSIT) == 0,
          "an S victim leaves no host copy");
    CHECK(count_action(tl_flow_match(TL_OPC_CLEANEVICT, 1, TL_SOCK_LS, 0), A_LLC_DEPOSIT) == 1,
          "an E victim lands in the LS LLC");
    CHECK(count_action(tl_flow_match(TL_OPC_DIRTYEVICT, 1, TL_SOCK_RS, 0), A_LLC_DEPOSIT) == 0 &&
          count_action(tl_flow_match(TL_OPC_DIRTYEVICT, 1, TL_SOCK_RS, 0), A_IMC_WRITE) == 1,
          "a dirty far victim goes to DRAM, not to a host LLC");

    /* the LLC writeback books no requester tracker near, and the home's far */
    f = tl_flow_match(TL_OPC_LLC_WB, 1, TL_SOCK_LS, 0);
    CHECK(count_action(f, A_TOR_ALLOC_REQ) == 0 && count_action(f, A_IMC_WRITE) == 1, "near LLC writeback");
    f = tl_flow_match(TL_OPC_LLC_WB, 1, TL_SOCK_RS, 0);
    CHECK(count_action(f, A_TOR_ALLOC_HOME) == 1 && count_action(f, A_TOR_FREE_HOME) == 1, "far LLC writeback");

    /* json emits and names every flow */
    FILE *o = tmpfile();
    CHECK(o != NULL, "tmpfile");
    CHECK(tl_flows_emit_json(o) == 0, "json");
    rewind(o);
    char buf[1 << 16];
    size_t n = fread(buf, 1, sizeof buf - 1, o);
    buf[n] = 0;
    CHECK(strstr(buf, "\"schema_version\": 1") && strstr(buf, "\"flow_id\": \"rdshared_near\"") &&
          strstr(buf, "\"completion_conditions\""), "json fields");
    CHECK(strstr(buf, "\"actions\": [\"tor_alloc_req\"]"), "json names actions");
    fclose(o);

    printf("tl_flows_test: ALL PASS (%d flows)\n", tl_flows_count());
    return 0;
}
