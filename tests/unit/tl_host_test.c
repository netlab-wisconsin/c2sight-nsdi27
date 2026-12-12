/* tl_host_test.c — the host state of ds s3.2.1 (plan Task 10).
 *
 * The load-bearing case is the SF: a full set must RECALL rather than drop a
 * tag, an evicting way stays LIVE and locked, a way freed by a recall goes to
 * the transaction that reserved it, and a request that finds every way locked
 * parks instead of stealing one.  Everything else here (LLC, directory, TOR
 * ledger, the per-queue_group FIFOs) is bookkeeping the engine reads back. */
#undef NDEBUG
#include <stdio.h>
#include <string.h>
#include "tl_host.h"
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)

#define MIN_CSV "tests/unit/data/tl_profile_min/modules.csv"
#define MIN_KV  "tests/unit/data/tl_profile_min/host_profile.kv"

int main(void)
{
    tl_profile_t p;
    CHECK(tl_profile_load(&p, MIN_CSV, MIN_KV, TL_ROUND_NEAREST) == 0, "profile");
    const int ncha[2] = { 4, 4 }, nimc[2] = { 2, 2 };
    tl_addr_map_t a;
    CHECK(tl_addr_init(&a, TL_PMAP_IDENTITY, 4096, 1, 36, ncha, nimc, TL_CHA_MOD, 4, 256) == 0, "addr");
    tl_host_t h;
    CHECK(tl_host_init(&h, &p, &a) == 0, "host init");
    tl_cha_t *c = tl_host_cha(&h, TL_SOCK_LS, 0);
    CHECK(c != NULL && tl_host_cha(&h, TL_SOCK_LS, 4) == NULL, "cha bounds");
    CHECK(tl_cha_fifo(c, "ingress_prq") != NULL && tl_cha_fifo(c, "nope") == NULL, "fifo per queue_group");
    CHECK(tl_cha_fifo(c, "llc") != NULL && tl_cha_fifo(c, "imc_rd") == NULL, "cha* groups only on a CHA");
    CHECK(tl_imc_fifo(tl_host_imc(&h, TL_SOCK_LS, 0), "imc_read") != NULL, "imc fifo");
    /* each instance has its OWN FIFO -- two CHAs must not share a service port */
    CHECK(tl_cha_fifo(tl_host_cha(&h, TL_SOCK_LS, 1), "ingress_prq") != tl_cha_fifo(c, "ingress_prq"),
          "one FIFO per CHA, not one per queue_group");

    /* SF set 0 holds lines whose (line>>6) % 4 == 0: 0x000, 0x100, 0x200, ... */
    uint64_t v = 0;
    CHECK(tl_sf_set_of(c, 0x000) == 0 && tl_sf_set_of(c, 0x100) == 0 && tl_sf_set_of(c, 0x040) == 1, "set map");
    CHECK(tl_sf_alloc(c, 0x000, TL_SF_S, 11, 0, &v) == TL_SFA_OK, "way 1 free");
    CHECK(tl_sf_alloc(c, 0x100, TL_SF_EM, 12, 0, &v) == TL_SFA_OK, "way 2 free");
    CHECK(c->sfs.live == 2 && c->sfs.inserts == 2, "two live");
    tl_sfstate_t st;
    CHECK(tl_sf_lookup(c, 0x100, &st) && st == TL_SF_EM, "lookup EM");
    CHECK(!tl_sf_lookup(c, 0x200, &st) && st == TL_SF_NONE, "miss reports NONE, not a stale state");
    /* third line: set full -> RECALL the LRU way.  0x100 was looked up last, so the victim is 0x000 (D14). */
    tl_sfa_rc_t rc = tl_sf_alloc(c, 0x200, TL_SF_S, 13, 10, &v);
    CHECK(rc == TL_SFA_RECALL && v == 0x000, "full set recalls the LRU way");
    CHECK(c->sfs.live == 2 && c->sfs.evictions_started == 1, "victim still live while evicting");
    /* a fourth line: one way is evicting (locked for 13), the other is live and unlocked -> RECALL on that other way */
    uint64_t v2 = 0;
    rc = tl_sf_alloc(c, 0x300, TL_SF_S, 14, 11, &v2);
    CHECK(rc == TL_SFA_RECALL && v2 == 0x100, "second recall picks the other way, never the evicting one");
    /* a fifth request: both ways evicting -> WAIT */
    uint64_t v3 = 0;
    CHECK(tl_sf_alloc(c, 0x400, TL_SF_S, 15, 12, &v3) == TL_SFA_WAIT && c->sfs.way_waits == 1, "both locked -> WAIT");
    CHECK(c->sfs.live + c->sfs.reserved <= 2, "live + reserved <= ways");
    /* recall of v completes: way freed, reserved for 13 */
    CHECK(tl_sf_remove(c, v, 100) == 13, "remove hands the way to its reserver");
    CHECK(c->sfs.live == 1 && c->sfs.reserved == 1 && c->sfs.removes == 1, "one live, one reserved");
    /* the reserved way is NOT handed to anyone else in the meantime */
    CHECK(tl_sf_alloc(c, 0x500, TL_SF_S, 99, 100, &v3) == TL_SFA_WAIT, "a reserved way is not stealable");
    CHECK(tl_sf_alloc(c, 0x200, TL_SF_S, 13, 100, &v3) == TL_SFA_OK && c->sfs.reserved == 0 && c->sfs.live == 2,
          "reserver allocates into its way");
    /* the parked txn 15 is still waiting; after the second recall completes, pending_pop returns 15 */
    CHECK(tl_sf_remove(c, v2, 200) == 14, "second way to 14");
    CHECK(tl_sf_alloc(c, 0x300, TL_SF_S, 14, 200, &v3) == TL_SFA_OK, "14 allocates");
    CHECK(tl_sf_pending_pop(c, 0x400) == 15, "pending queue pops 15 first (FIFO)");
    CHECK(tl_sf_pending_pop(c, 0x400) == 99, "then 99");
    CHECK(tl_sf_pending_pop(c, 0x400) == 0, "then empty");
    CHECK(tl_sf_alloc(c, 0x400, TL_SF_S, 15, 201, &v3) == TL_SFA_RECALL, "15 now triggers its own recall");
    /* an upgrade of a line the SF already tracks is an UPDATE, not a second insert */
    {
        uint64_t before = c->sfs.inserts, upd = c->sfs.updates;
        CHECK(tl_sf_alloc(c, 0x300, TL_SF_EM, 77, 202, &v3) == TL_SFA_OK, "re-alloc of a tracked line");
        CHECK(c->sfs.inserts == before && c->sfs.updates == upd + 1, "a tracked line is updated, not re-inserted");
        CHECK(tl_sf_lookup(c, 0x300, &st) && st == TL_SF_EM, "the state moved");
        CHECK(tl_sf_update(c, 0x300, TL_SF_S) == 1 && tl_sf_update(c, 0xdead00, TL_SF_S) == 0, "update hit / miss");
    }
    /* integrals: live has been 1 or 2 the whole time, so the area is positive and the peak is 2 */
    tl_host_advance(&h, 1000);
    CHECK(c->sfs.area_live > 0 && c->sfs.peak_live == 2, "sf integral + peak");
    CHECK(c->sfs.pending_peak >= 2, "the pending queue peak was recorded");

    /* LLC geometry MUST come from the kv (init fails without llc_sets/llc_ways); the fixture says 2 sets x 2 ways */
    CHECK(c->llc_sets == 2 && c->llc_ways == 2, "llc geometry from the kv");
    uint64_t vl; int vd;
    CHECK(tl_llc_deposit(c, 0x40, 1, &vl, &vd) == 0, "first deposit evicts nothing");
    CHECK(tl_llc_deposit(c, 0xc0, 0, &vl, &vd) == 0, "second fits (same set: (0x40>>6)%2 == (0xc0>>6)%2 == 1)");
    CHECK(tl_llc_deposit(c, 0x140, 0, &vl, &vd) == 1 && vl == 0x40 && vd == 1, "third evicts the LRU dirty line");
    CHECK(c->llc_dirty_evictions == 1, "dirty eviction counted");
    int d;
    CHECK(tl_llc_lookup(c, 0xc0, &d) && !d, "lookup clean hit");
    CHECK(!tl_llc_lookup(c, 0x40, &d), "the victim is gone");
    CHECK(tl_llc_deposit(c, 0xc0, 1, &vl, &vd) == 0, "re-depositing a resident line evicts nothing");
    CHECK(tl_llc_lookup(c, 0xc0, &d) && d, "and can turn it dirty");
    CHECK(tl_llc_remove(c, 0xc0) == 1 && tl_llc_remove(c, 0xc0) == 0, "remove is idempotent");

    /* directory */
    CHECK(tl_dir_get(&h, 0x9999) == TL_DIR_I, "cold directory is I");
    tl_dir_set(&h, 0x9999, TL_DIR_A);
    CHECK(tl_dir_get(&h, 0x9999) == TL_DIR_A && h.dir_updates == 1, "set A");
    for (uint64_t l = 0; l < 5000; l++) tl_dir_set(&h, l << 6, TL_DIR_A);
    for (uint64_t l = 0; l < 5000; l++) CHECK(tl_dir_get(&h, l << 6) == TL_DIR_A, "directory survives growth");
    CHECK(tl_dir_get(&h, 0x9999) == TL_DIR_A, "and keeps the old key");
    tl_dir_set(&h, 0x9999, TL_DIR_I);
    CHECK(tl_dir_get(&h, 0x9999) == TL_DIR_I, "a state can go back to I");

    /* TOR ledger: alloc at 1010, free at 1110 -> residency 100, area 100.
     * The ticks are past the tl_host_advance(&h, 1000) above on purpose: the
     * integrals only ever move FORWARD, so a stale `now` contributes nothing
     * and the area identity below would not hold. */
    tl_cha_t *t = tl_host_cha(&h, TL_SOCK_RS, 2);
    tl_tor_alloc(t, TL_TOR_PRQ, 1010);
    CHECK(t->tor[TL_TOR_PRQ].live == 1 && t->tor[TL_TOR_PRQ].peak == 1, "tor live");
    tl_tor_free(t, TL_TOR_PRQ, 1010, 1110);
    CHECK(t->tor[TL_TOR_PRQ].live == 0 && t->tor[TL_TOR_PRQ].sum_residency == 100 &&
          t->tor[TL_TOR_PRQ].frees == 1, "tor free + residency");
    /* the classes are separate ledgers */
    tl_tor_alloc(t, TL_TOR_IPQ, 1200);
    CHECK(t->tor[TL_TOR_IPQ].live == 1 && t->tor[TL_TOR_PRQ].live == 0, "PRQ and IPQ are separate");
    tl_tor_free(t, TL_TOR_IPQ, 1200, 1400);
    /* the area identity of ds s5.1 over a fully drained window */
    {
        unsigned __int128 sum = t->tor[TL_TOR_PRQ].sum_residency + t->tor[TL_TOR_IPQ].sum_residency;
        unsigned __int128 area = t->tor[TL_TOR_PRQ].area + t->tor[TL_TOR_IPQ].area;
        CHECK(sum == area, "sum(residency) == occupancy integral once the window is drained");
    }

    tl_host_free(&h);
    tl_addr_free(&a);
    tl_profile_free(&p);
    puts("tl_host_test: ALL PASS");
    return 0;
}
