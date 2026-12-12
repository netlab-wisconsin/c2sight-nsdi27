# TGEN Walker — Host Programming Guide

How host software drives the traffic generator's **walker**: the per-engine
address source that makes the device hit one `(CHA, set)` bucket instead of
walking `base + i*stride`.

- **Hardware contract (normative):** [`fpga_spec.md` §4.13](fpga_spec.md).
- **Methodology authority (why, matrix, gates):**
  `doc/specs/done/2026-08-22-device-cha-set-walker-ds.zh.md`,
  execution sheet
  `…-plan.zh.md`.
- **This document** is the host-side operating manual: the math the host owns,
  the API to build, the launch sequences, the bring-up ladder, and the ways it
  fails.

**State of the world (updated 2026-08-23).** The RTL exists and passes the
Verilator gate (K-family 13/13). **The bitstream carrying it IS on the part**
(BAR2 `TIMESTAMP = 0x2026_0822_0529`, `TGEN_WALK_ID = 0x0018_3306_1001_574B`,
verified 2026-08-23, survives a reboot), **M2 passed** (all 8 rungs,
`log/smoke/tgen_walk_shadow_20260823_091452.txt`) and **M3's minimal matrix
passed** (G0 ok, 48/48 cells, `log/device_cha_set_walker/20260823_092110_m3/`;
results in `doc/closed_issues/device_cha_set_walker/README.md`). The first
consumer — the ldir_sf_busy device rows — is in `home_interf_probe`
(`doc/specs/done/2026-08-23-ldir-sf-busy-device-rows-plan.zh.md`). The rest of this
paragraph describes the state BEFORE that: The host code of §3 and §4 — `plat_walk*` and
`tgen_walk_*` — is now **written and green under `make check`** (M0):
`tests/unit/plat_walk_test` and the walker cases in `tests/unit/tgen_abi_test`.
Everything from §5 onward is still either a contract you must honour or a
design you are being handed; **nothing in this document is a measurement of
silicon**, and the only numbers that came from running anything are the ACC
collision rates in §6.3, which are properties of the host's own golden model.

---

## 1. The model in one page

The walker turns a counter into an address through a constant AND-XOR tree:

```
addr(i) = BASE ^ XOR_{ j < m, code(i)[j] } K_j          code(i) = gray ? i ^ (i >> 1) : i
```

So the engine enumerates the affine subspace `BASE ⊕ span{K_0 … K_{m-1}}`,
`2^m` distinct addresses, one per issued request, at full issue rate.

Why that shape: on this machine the CHA slice of a PA inside one 1 GiB window
is (measured to be) an XOR-linear function of the PA bits, and the set index is
a verified bit field. "Every line in this window that homes to CHA X and lands
in set Y" is therefore the solution set of a linear system over GF(2) — an
affine subspace. The host solves the system; the device only needs a base point
and a basis.

**The division of labour is the whole point.** The RTL knows nothing about
slice hashing, set indices, HitMe classes or SNC. Retarget the walker at a
different structure (SF → LLC → HitMe conflict class) and only the host's
masks change.

**The one invariant, which every check reduces to:**

> the `i`-th address consumed by a handshake == `plat_walk_addr(BASE, K, m, i, gray)`

Four things the hardware gives you to test it: `TGEN_WALK_STATUS.cnt`,
`TGEN_WALK_ADDR_RB`, `TGEN_WALK_ACC`, and two **shadow** run modes that step
the address generator with *nothing* on the wire.

---

## 2. Prerequisites and the capability gate

Before any walker MMIO, in this order:

1. **BAR enabled** — `sudo setpci -s <BDF> COMMAND=0x006`; `plat_preflight()`
   checks it and records it in the manifest.
2. **64-bit MMIO only** — `rd64`/`wr64`. A 32-bit access to a 4-byte offset
   produces `byteenable = 0xF0` and is silently mangled. The driver must not
   expose a 32-bit entry point for these registers.
3. **One process owns the FPGA** — one `tgen_handle_t`, one CLST monitor.
4. **Read `TGEN_WALK_ID` and refuse if it does not match.**

```c
uint64_t id;
if (tgen_walk_probe(h, &id) != 0)          /* errno == ENODEV */
        die("this bitstream has no walker (TGEN_WALK_ID = 0x%016llx)", id);
/* expected: 0x0018_3306_1001_574B → magic "WK", version 1, NBASIS 16,
 *           KLO 6, KHI 51, CNT_W 24                                      */
```

This gate is not optional politeness. On a bitstream built before the walker,
`0x0400` decodes to `SLAVE_NONE`: **writes are silently dropped and reads
return 0**. Without the ID check, a walker task on an old image degrades into
"walk_en never took effect, so the engine ran a stride task from
`TGEN_ADDRESS`" — which completes successfully, produces plausible traffic, and
answers a different question than the one you asked.

Second line of defence: after programming a bank, **read all 18 registers back
and compare**. `tgen_walk_write_bank()` below does that.

Also record `avmm_check_version()`'s `TIMESTAMP` in the run manifest
(`bitstream_timestamp`) next to `walk_id`, so a run can be tied to an image.

---

## 3. Step 1 — solve for the family (L0, pure, no hardware)

New module, no I/O, unit-testable: `include/platform/plat_walk.h`,
`src/platform/plat_walk.c`.

### 3.1 Input: the measured address map

[`plat_addr_map_t`](../include/platform/plat_addr_map.h) is the measured,
XOR-linear slice table for **one 1 GiB window**:

```
cha(pa) = base_cha ^ XOR over set bits b of (pa ^ base_pa) of delta[b]
```

The solver may run only when the map is usable: `base_cha >= 0`,
`linear == 1`, `nslice` a power of two (16 per cluster under SNC), the set
range `set_lo/set_hi` **verified** (never assume PA[16:6]), and every needed
`delta[b]` measured. Anything else ⇒ refuse, do not guess.

Free bits are `[PLAT_ADDR_BIT_LO, PLAT_ADDR_BIT_HI]` = PA[29:6] minus the set
field when a set is being pinned; on this rig that leaves PA[29:17], 13 bits.

### 3.2 The API to write

```c
#define PLAT_WALK_MAX_M    16                 /* hardware has 16 basis regs   */
#define PLAT_WALK_SET_FREE 0xFFFFFFFFu        /* "whole CHA, any set"         */

typedef struct {
        uint64_t base;                        /* a0: proven cha == X, set == Y */
        uint64_t basis[PLAT_WALK_MAX_M];      /* K_j, all inside PLAT_ADDR_WIN_MASK */
        int      m;                           /* min(m_full, PLAT_WALK_MAX_M) */
        int      m_full;                      /* true kernel dimension        */
        int      npivot;                      /* independent slice directions  */
        int      cha;  uint32_t set;          /* the bucket                    */
} plat_walk_t;

int      plat_walk_solve (const plat_addr_map_t *map, int cha, uint32_t set, plat_walk_t *w);
uint64_t plat_walk_addr  (const plat_walk_t *w, uint32_t i, int gray);   /* golden       */
uint64_t plat_walk_acc   (const plat_walk_t *w, uint32_t n, int gray);   /* golden digest */
int      plat_walk_verify(const plat_addr_map_t *map, const plat_walk_t *w,
                          uint32_t *first_bad);                  /* 1 = all pass */
int      plat_walk_split (const plat_walk_t *w, plat_walk_t *p1, plat_walk_t *p0);
void     plat_walk_print (const plat_walk_t *w, void *fp);       /* raw/basis_*.txt */
```

`solve` returns 0, `-1` (map unusable), or `-2` (target CHA unreachable — only
happens with `nslice < 16` or a partial map).

### 3.3 The algorithm

Augmented Gaussian elimination over GF(2), pivot-indexed, **carrying a tag**:

1. For each free bit `b` ascending: `v = delta[b]` (the 4-bit CHA vector),
   `tag = 1 << b`. Reduce `v` against the existing pivots from the high bit
   down; every time a pivot is used, XOR its tag into `tag`.
   - `v == 0` ⇒ `tag` is a **kernel mask** `K_j`: flipping exactly those PA
     bits together does not change the slice.
   - `v != 0` ⇒ install `v` as the pivot for its highest set bit, remember its
     tag, `npivot++`.
2. Each `K_j` contains a *private* bit (the `b` that produced it, present in no
   other mask), so the masks are automatically linearly independent and the
   `2^m` addresses are automatically distinct — no extra check needed.
3. `a0`: take `base_pa`, force the set field to `Y` → `w0`. Compute
   `c1 = plat_addr_cha_of(map, w0)` — the set bits participate in the slice
   hash, so this must be evaluated, not assumed. Reduce `need = c1 ^ X` against
   the same pivots, collect the tag, `a0 = w0 ^ tag`. Back-substitution only
   touches pivot bits, which are free bits, so the set field is untouched.
4. If `m_full > PLAT_WALK_MAX_M`, keep the first 16 masks: any subset of the
   kernel still spans a coset entirely inside the bucket, it is just not the
   whole family. (`set == FREE` gives `m_full ≈ 20` on this rig, so this path
   is real — covering a whole CHA needs several launches with different `BASE`.)

Do **not** reuse `msgf_basis_add()` from the HitMe mask scan: it stores the
reduced vectors but not the tags, and the tag is exactly what the walker needs.
This is a new primitive, not a second copy of an old one.

### 3.4 The golden model — write it once, use it four times

```c
uint64_t plat_walk_addr(const plat_walk_t *w, uint32_t i, int gray)
{
        uint32_t code = gray ? (i ^ (i >> 1)) : i;
        uint64_t a = w->base;
        for (int j = 0; j < w->m; j++)
                if ((code >> j) & 1) a ^= w->basis[j];
        return a;
}

uint64_t plat_walk_acc(const plat_walk_t *w, uint32_t n, int gray)
{
        uint64_t acc = 0;
        for (uint32_t i = 0; i < n; i++)
                acc = ((acc << 1) | (acc >> 63)) ^ plat_walk_addr(w, i, gray);
        return acc;
}
```

The same function is the reference for the unit test, the shadow comparison,
the Verilator TB vectors (`plat_walk_test --emit-vectors`), and the ISSUE-phase
`ACC` check.

### 3.5 The gate you cannot skip

`plat_walk_verify()` runs all `2^m` addresses through `plat_addr_cha_of()` and
`plat_addr_set_of()` and asserts every one lands in the bucket, plus a bounds
check that each address stays inside the window
(`(addr & ~PLAT_ADDR_WIN_MASK) == (base_pa & ~PLAT_ADDR_WIN_MASK)`).
Then confirm ~8 of them on the real machine with `plat_addr_cha_probe()`.

**The solver is the only place in this system that can be wrong silently.** A
sign error in the elimination produces addresses that are perfectly
self-consistent, that the hardware will reproduce exactly, and that hit the
wrong bucket. No hardware gate can catch that — only the predicate sweep and
the real-machine spot check can.

### 3.6 Splitting across the two ports

```
p1 = { base,             K_0 … K_{m-2} }
p0 = { base ^ K_{m-1},   K_0 … K_{m-2} }
```

Two disjoint cosets of `2^{m-1}` each whose union is exactly the family. Pure
host arithmetic — the RTL has no idea two engines are cooperating. Aggregate
issue ceiling is 2 × ~400 Mops/s; a single port cannot reach the tens-of-GiB/s
regime.

---

## 4. Step 2 — the driver mirror (L1)

Add to [`include/device/traffic_generator.h`](../include/device/traffic_generator.h) /
`src/device/traffic_generator.c`. Mark the block
*"hand-synced with `traffic_generator_pkg.sv` `TGEN_WALK_*`"*.

### 4.1 Register mirror

```c
#define TGEN_WALK_BANK(p)         (0x0400u + 0x100u * (p))   /* p == CONFIG_Pp */
#define TGEN_WALK_BASE_REG(p)     (TGEN_WALK_BANK(p) + 0x00u)
#define TGEN_WALK_BASIS_REG(p,j)  (TGEN_WALK_BANK(p) + 0x08u + 8u * (j))
#define TGEN_WALK_CTRL_REG(p)     (TGEN_WALK_BANK(p) + 0x88u)
#define TGEN_WALK_STEP_REG(p)     (TGEN_WALK_BANK(p) + 0x90u)
#define TGEN_WALK_STATUS_REG(p)   (TGEN_WALK_BANK(p) + 0x98u)
#define TGEN_WALK_ADDR_RB_REG(p)  (TGEN_WALK_BANK(p) + 0xA0u)
#define TGEN_WALK_ACC_REG(p)      (TGEN_WALK_BANK(p) + 0xA8u)
#define TGEN_WALK_ID_REG(p)       (TGEN_WALK_BANK(p) + 0xB0u)

#define TGEN_WALK_NBASIS          16
#define TGEN_WALK_ID_MAGIC        0x574Bu
#define TGEN_WALK_CTRL_EN_BIT     (1u << 0)
#define TGEN_WALK_CTRL_GRAY_BIT   (1u << 1)
#define TGEN_WALK_CTRL_MODE_SHIFT 2u
#define TGEN_WALK_CTRL_M_SHIFT    4u

typedef enum { TGEN_WALK_ISSUE = 0, TGEN_WALK_SHADOW_STEP = 1,
               TGEN_WALK_SHADOW_FREE = 2 } tgen_walk_mode_t;

typedef struct {
        int              en;      /* 0 = this task does not walk (the default) */
        int              gray;
        tgen_walk_mode_t mode;
        int              m;
        uint64_t         base;
        uint64_t         basis[TGEN_WALK_NBASIS];
} tgen_walk_cfg_t;

typedef struct {                  /* STATUS + the two readback registers */
        uint32_t cnt;  int en, gray, mode, m;
        uint64_t addr_rb, acc;
} tgen_walk_rb_t;
```

`tgen_config_t` gains one field, **by value**: `tgen_walk_cfg_t walk;`.

Pure functions (pinned by `tests/unit/tgen_abi_test`):

```c
uint64_t tgen_walk_pack_ctrl(const tgen_walk_cfg_t *w);   /* {en=1,gray=1,mode=2,m=9} → 0x09B */
int      tgen_walk_unpack_id(uint64_t id, int *version, int *nbasis, int *klo, int *khi);
void     tgen_walk_unpack_status(uint64_t st, tgen_walk_rb_t *rb);
int      tgen_walk_validate(const tgen_config_t *cfg, uint32_t mode,
                           char *why, size_t why_len);
```

`tgen_walk_validate()` takes `mode` explicitly because `TGEN_MODE` is a
separate sticky register, not a field of `tgen_config_t`, and two of the seven
guard rows below depend on it. Same shape as `tgen_pressure_validate()`. The
driver reads `TGEN_MODE_REG` once per walking launch and passes it in; a
`walk.en == 0` task never pays for that read.

MMIO functions:

```c
int tgen_walk_probe   (tgen_handle_t *h, uint64_t *id);        /* ENODEV if magic is wrong  */
int tgen_walk_readback(tgen_handle_t *h, int port, tgen_walk_rb_t *rb);
int tgen_walk_step    (tgen_handle_t *h, int port, uint32_t expect_cnt,
                       uint64_t *addr, uint32_t timeout_us);
int tgen_walk_disarm  (tgen_handle_t *h);                      /* both banks: CTRL := 0      */
```

### 4.2 Bit layouts (mirror them, do not re-derive them)

| Register | Field | Bits |
|---|---|---|
| `TGEN_WALK_CTRL` | `en` / `gray` / `run_mode` / `m` | `[0]` / `[1]` / `[3:2]` / `[8:4]` |
| `TGEN_WALK_STATUS` | `cnt` / `en` / `gray` / `run_mode` / `m` | `[23:0]` / `[24]` / `[25]` / `[27:26]` / `[32:28]` |
| `TGEN_WALK_BASIS_j` | `K_j` | `[51:6]` stored; `[63:52]`, `[5:0]` RAZ/WI |
| `TGEN_WALK_ID` | magic / version / NBASIS / KLO / KHI / CNT_W | `[15:0]` / `[23:16]` / `[31:24]` / `[39:32]` / `[47:40]` / `[55:48]` |

`TGEN_WALK_BASE` is a plain 64-bit RW register; the tree rewrites only
`[51:6]`, so `[63:52]` and `[5:0]` pass through from what you wrote — **write a
64 B-aligned base**.

Because `BASIS` drops the low six bits, the readback of a mask you wrote
un-shifted or with junk in `[5:0]` differs from what you sent. That is the
point: the readback compare turns a silent wrong-address run into an `EIO`.

### 4.3 Writing a bank

```c
/* Writes BASE, the 16 BASIS, CTRL for @port, then reads all 18 back.
 * A mismatch is EIO: on a bitstream without the walker the writes vanish.
 * With walk.en == 0 only CTRL := 0 is written — the sticky rule.            */
static int tgen_walk_write_bank(tgen_handle_t *h, int port,
                                const tgen_walk_cfg_t *w)
{
        if (!w->en)
                return reg_wr64(h, TGEN_WALK_CTRL_REG(port), 0);

        if (reg_wr64(h, TGEN_WALK_BASE_REG(port), w->base)) return -1;
        for (int j = 0; j < TGEN_WALK_NBASIS; j++)
                if (reg_wr64(h, TGEN_WALK_BASIS_REG(port, j),
                             j < w->m ? w->basis[j] : 0)) return -1;

        uint64_t ctrl = tgen_walk_pack_ctrl(w);
        if (reg_wr64(h, TGEN_WALK_CTRL_REG(port), ctrl)) return -1;

        uint64_t v;                                   /* readback compare */
        if (reg_rd64(h, TGEN_WALK_BASE_REG(port), &v) || v != w->base) goto bad;
        for (int j = 0; j < TGEN_WALK_NBASIS; j++) {
                uint64_t want = (j < w->m ? w->basis[j] : 0)
                              & 0x000FFFFFFFFFFFC0ULL;   /* PA[51:6] only */
                if (reg_rd64(h, TGEN_WALK_BASIS_REG(port, j), &v) || v != want)
                        goto bad;
        }
        if (reg_rd64(h, TGEN_WALK_CTRL_REG(port), &v) || v != ctrl) goto bad;
        return 0;
bad:
        errno = EIO;
        return -1;
}
```

### 4.4 THE STICKY-CONFIG RULE, fourth entry

`TGEN_WALK_BASE`, the 16 `BASIS` and `TGEN_WALK_CTRL` are **sticky**: they
survive `TGEN_SOFT_RESET`, task completion and process exit, exactly like
`TGEN_MODE`, `TGEN_RATE` and `TGEN_PRESSURE_OPS`. A leaked `walk_en = 1` does
not break *your* run — it breaks the *next* process's plain stride task, which
will quietly walk a scattered address family instead.

So:

- **Every** launch path (`tgen_run*`, `tgen_dual_launch*`, `tgen_pressure_start`)
  calls `tgen_walk_write_bank()` for the port it is arming, unconditionally.
  `walk.en == 0` ⇒ it writes `CTRL = 0`. Zero-initialised `tgen_config_t`
  therefore disarms the walker, which is what every existing caller does by
  construction.
- `tgen_pressure_disarm()` and every failure/signal exit path also call
  `tgen_walk_disarm()`.
- The hardware smoke's recovery ladder starts with `tgen_walk_disarm()`.

### 4.5 Host-side validation, before the hardware sees it

`tgen_walk_validate()` mirrors the RTL guard so the caller gets a sentence
instead of a `TGEN_STATUS_REFUSED`. Refuse (`EINVAL`, no MMIO) on:

| Condition | Why |
|---|---|
| `m > 16` | only 16 basis registers |
| `mode == 3` | reserved encoding |
| `do_followup_rd` | the follow-up read targets `cfg_address`, not a family member |
| shadow **and** pressure with `pressure_ops == 0` | a manual-pressure shadow never terminates |
| shadow **and** `TGEN_MODE_FENCE_WRITES` | the barrier waits for a `B` that never arrives |
| `base & 0x3F` | base must be line-aligned |
| any `basis[j]` with bits outside `[51:6]` | those bits are dropped by the register |
| *(inherited)* the pressure guard rows | unchanged |

Keep this table and `fpga_spec.md` §4.13.7 in sync; a divergence shows up as a
`TGEN_STATUS_REFUSED` that the host said was fine.

---

## 5. Step 3 — launching

The order below is a **contract**, not a style: `BASE`/`BASIS` cross into the
AXI domain as a quasi-static bus and are latched by the engine on `cfg_load`
(the cycle the `CONFIG`/`LAUNCH` packet pops out of the command FIFO). `CTRL`
rides that same packet.

```
(port idle) → write BASE, BASIS_0..15, CTRL → CONFIG_Pp / DATA_FRAME_VALID → START_BOTH
```

Rewriting the bank after `CONFIG` affects the **next** task, not the armed one
(the Verilator TB pins this: K9).

Always also program the legacy registers even though the walker overrides two
of them:

- `TGEN_ADDRESS = walk.base` — the RTL runs from `wk_base`, but
  `TGEN_DBG_CURR_ADDR` and the trace readers show `cfg_address`; keeping them
  equal means the two views can never disagree about which run this was.
- `TGEN_STRIDE = 64` — unused for address generation, still range-checked by
  the pressure guard.
- `TGEN_TIMES` = how many addresses (see §5.1).

### 5.1 What `TGEN_TIMES` means

| Case | Meaning |
|---|---|
| `TIMES ≤ 2^m`, `MODE[3] = 0` | a prefix of the family, every address distinct (a 25-line way probe is `TIMES = 25`) |
| `TIMES = 2^m` | the whole family, once |
| `TIMES = k * 2^m` | the family `k` times; lap `k` is the reflected-Gray image of lap `k−1` (binary order repeats verbatim) — still a permutation of the same set |
| `MODE[3] = 1` (pressure) | `TIMES` is the **lap length**; the walker wraps to `cnt = 0`/`BASE`, and `TGEN_PRESSURE_OPS` decides the total (0 = until `STOP_BOTH`) |

`m = 0` is legal: a single-line hammer.

### 5.2 Single port (legacy path)

```c
tgen_config_t cfg = {0};
cfg.address    = w.base;
cfg.stride     = 64;
cfg.times      = 1u << w.m;
cfg.cache_hint = TGEN_HINT_RD_NC;      /* the witness hint — see §7 */
cfg.is_write   = 0;
cfg.walk       = (tgen_walk_cfg_t){ .en = 1, .gray = 1,
                                    .mode = TGEN_WALK_ISSUE,
                                    .m = w.m, .base = w.base };
memcpy(cfg.walk.basis, w.basis, sizeof cfg.walk.basis);

tgen_status_t st;
tgen_run(h, &cfg, &st);                /* blocks to completion + ACK */
```

`LAUNCH_LEGACY` always uses **bank 1** (port 1 / `aximm1`).

### 5.3 Two ports, one family

```c
plat_walk_t w1, w0;
plat_walk_split(&w, &w1, &w0);
/* cfg1.walk ← w1 (bank 1), cfg0.walk ← w0 (bank 0); times = 1 << (w.m - 1) each */
tgen_dual_launch(h, &cfg1, &cfg0, /*flags*/ 0);
tgen_wait_batch(h, &res);
```

The alternation that gives the two ports different walk configs out of one
register bank is:
`write CTRL(1)` → `CONFIG_P1` → `write CTRL(0)` → `CONFIG_P0` → `START_BOTH`.
`CONFIG_P0` carries bank 0's CTRL; everything else carries bank 1's.

Verify: each port's `ACC` matches its own golden model, the two `ACC`s differ,
and `req_counter(p1) + req_counter(p0) == 2^m`.

Note the asymmetry with `TGEN_MODE`: mode is one sticky register shared by both
engines that the *driver* does not write in `tgen_dual_launch()` (use
`tgen_dual_launch_modes()` to differ per leg), whereas walker CTRL lives in the
per-port bank and is snapshotted into each leg's packet automatically. Both end
up per-leg in the hardware; only the host-side plumbing differs.

### 5.4 Pressure (sustained antagonist)

Set `TGEN_MODE[3]`, keep `TIMES = 2^m` as the lap, use `TGEN_PRESSURE_OPS` for
the budget, and remember the pressure guard still applies in full — read-only
hints (`RdCurr`/`RdShared`/`RdOwn`), host-attached target, `STRIDE` a non-zero
multiple of 64, no trace running. Manual (`PRESSURE_OPS = 0`) pressure ends
only via `STOP_BOTH`/soft reset and reports `TASK_STOPPED`; the task counters
are 32-bit, so **do not run manual pressure past ~5 s** — BSTAT is the
instrument for that window.

---

## 6. Step 4 — the bring-up ladder (shadow modes)

Shadow modes step the address generator with **every AXI `valid` clamped to
0**. No request leaves the engine, no cache line is touched, no trace beat is
pushed — but `cnt`, `ADDR_RB`, `ACC`, the completion path, the cycle counter
and BSTAT all behave exactly as in a real run. This is how you prove the
hardware's sequence against the golden model without perturbing the machine,
and it is safe to run on a busy host.

### 6.1 `SHADOW_FREE` — long sequences, one comparison

```c
cfg.walk.mode = TGEN_WALK_SHADOW_FREE;
cfg.times     = 1u << w.m;
tgen_run(h, &cfg, &st);                       /* completes on its own */

tgen_walk_rb_t rb;
tgen_walk_readback(h, /*port*/ 1, &rb);
ok = rb.cnt == cfg.times
  && rb.acc == plat_walk_acc(&w, cfg.times, gray)
  && rb.en && rb.m == w.m && rb.gray == gray;
```

One address per `axi_clk` cycle: 2^16 steps take ~164 µs.

Read the trio **after** completion, never during an `ISSUE` run (they cross
domains unsynchronized). They survive completion and the ACK, and the counters
to compare them against are the completion snapshot —
`tgen_batch_result_t.p*.req_counter` / `TGEN_DBG_COUNTERS` /
`TGEN_P0_COUNTERS`, which the CSR latches from the response packet — not
anything sampled mid-run.

### 6.2 `SHADOW_STEP` — address-by-address

```c
cfg.walk.mode = TGEN_WALK_SHADOW_STEP;
cfg.times     = N;
tgen_dual_launch(h, &cfg, NULL, 0);           /* NON-BLOCKING: CONFIG_P1 + START_BOTH */
for (uint32_t k = 0; k < N; k++) {
        tgen_walk_step(h, 1, k + 1, &addr, /*timeout_us*/ 1000);
        ok &= (addr == plat_walk_addr(&w, k, gray));
}
tgen_wait_batch(h, &res);                     /* DONE + ACK */
```

Three things to get right:

- **The launch must be non-blocking.** `tgen_run()` waits for completion, and a
  `SHADOW_STEP` task does not complete until you have stepped it — so a
  blocking launch deadlocks until the timeout.
- **`TGEN_WALK_STEP` is a pulse, not a queue.** A step that arrives while the
  engine is not in `EXEC_REQ` (task finished, or never started) is **dropped**.
  That is why the protocol is "write, then poll `cnt` until it reaches `k+1`",
  never "write N times and read once".
- **Seeking** is just stepping: address `i` is what you see after `i+1` steps.

### 6.3 `ACC` is a weak witness on a complete family — read this before trusting it

`ACC ← rotl1(ACC) ^ addr` is sensitive to order, omissions and duplicates,
which a plain XOR sum is not (a plain XOR over a full family is identically 0
for `m ≥ 1`). But the rotation has period 64, so a walk whose length is a
multiple of 128 cancels itself:

| full-family length | digest, Gray **and** binary order |
|---|---|
| `m ≤ 6` (`n ≤ 64`) | discriminating — depends on `BASE` and every mask |
| `m = 7` (`n = 128`) | collapses to **one bit**: only `0x0` or `0xFFFF_FFFF_FFFF_FFFF` occurs |
| `m ≥ 8` (`n ≥ 256`) | **identically `0x0`**, for every `BASE` and every mask set |

So on this rig's expected `m = 9`, "`ACC` matched the golden model" over the
full family means only "both sides computed 0". It is still a useful
*consistency* check (the golden model degenerates the same way), but it is not
evidence about addresses.

**And the digest is weaker than "order-sensitive" suggests.** Measured over
1000 random XOR-linear maps by `tests/unit/plat_walk_test.c`:

| what the digest was asked to separate | collisions |
|---|---|
| 8 addresses vs 7, same order | 0 / 998 |
| 8-address prefix, Gray vs binary | **12 / 998** |
| `2^m − 1` prefix, Gray vs binary | 0 / 998 |
| full `2^m` family, Gray vs binary | 998 / 998 (both are 0) |

So a short prefix does **not** reliably tell the two code orders apart: for
about 1 % of families the Gray and binary digests of the first 8 addresses are
equal. `2^m − 1` separated every family, in both directions, which is what
makes it the length to use rather than merely a length that avoids the
multiple-of-128 collapse. The unit test keeps the 8-prefix collision rate as a
bound (`< 5 %`); if it ever climbs, the ladder's `ACC` step is checking less
than it claims and `SHADOW_STEP` is the only real witness left.

Practical rule: **`cnt` + a discriminating length + `SHADOW_STEP`.**

- always assert `cnt == TIMES` alongside the digest;
- for the digest to say anything, use a length that is not a multiple of 128 —
  `2^m − 1` is the natural choice, and the 25-line way-probe prefix works too;
- run `SHADOW_STEP` over the first 32 addresses (and, on a new bitstream, over
  a `2^m − 1` prefix) for the exact, per-address comparison.

### 6.4 Suggested ladder for a new bitstream

1. `TGEN_WALK_ID` unpacks to `{version 1, nbasis 16, klo 6, khi 51}`.
2. Bank write/readback, including RAZ/WI: write `0xFFFF_FFFF_FFFF_FFFF` to a
   `BASIS`, read back `0x000F_FFFF_FFFF_FFC0`.
3. `SHADOW_FREE` for `m ∈ {0, 1, 9, 16}` with `TIMES = 2^m` and with
   `TIMES = 2^m − 1`: `TASK_SUCCESS`, `cnt` exact, `acc` exact.
4. `SHADOW_STEP`, 32 steps, address-exact; then one extra `STEP` after the task
   is done — `cnt` must not move.
5. The refuse table: `m = 17`, `mode = 3`, follow-up read, shadow + manual
   pressure, shadow + fence ⇒ `TGEN_STATUS_REFUSED`, and `TGEN_DEVICE_READY`
   still healthy afterwards (a refusal issues nothing, so retry is safe).
6. Legacy zero-regression: a `walk.en = 0` `tgen_run_read()` behaves as before
   and `TGEN_WALK_CTRL` reads back 0.
7. `tgen_walk_disarm()`, then `bin/tgen_test` to confirm the generator is clean.

Steps 1–7 need no address map and no PMON — the demo vectors of §9 are fine,
because a shadow run never leaves the chip and the addresses need not be real.

---

## 7. Step 5 — `ISSUE` with a witness

Shadow proves the *sequence*. Only PMON proves the *landing site*.

The witness is a per-CHA `TOR_INSERTS` WORK−IDLE differential over the local
socket's CHAs, taken with the existing `src/coherence/instruments` window — do
not hand-roll another PMON program/snap/delta block.

```
program all CHAs on the socket → IDLE window → snapshot
    launch the walker task (ISSUE)
snapshot → per-CHA delta = WORK − IDLE
```

Expectation: the target CHA takes ≥ 0.9 × `len`, every other CHA ≤ 0.05 ×
`len`.

Three things that decide whether this reading means anything:

- **Calibrate first (G0).** Which TOR queue a *device* request lands in has not
  been pinned in this repo. Before the matrix, run a stride-mode read of one
  line whose CHA is known from `plat_addr_cha_probe()`, and see which CHA and
  which umask light up. The chosen umask goes in the manifest. If G0 does not
  produce a single dominant CHA, the witness is not calibrated and the rest of
  the run is meaningless.
- **Use `RD_NC` for witness rows.** `RdCurr` does not allocate in the DCOH, so
  every op reaches the host and the TOR count equals the op count. With
  `RD_SHARED`/`RD_OWNED`, a second lap hits in the device cache and never
  reaches the CHA — the counter under-reports and that is the device's
  behaviour, not a walker bug.
- **The witness sees CHA, not set.** There is no per-set counter anywhere in
  PMON. "set == Y" is guaranteed only by the host predicate
  (`plat_addr_set_of`, a verified bit field) — the hardware offers no
  independent evidence for it.

Also check `ACC == plat_walk_acc(req_counter)` after every ISSUE cell: it costs
one MMIO read and it is the link between "the sequence I validated in shadow"
and "the traffic I just generated".

---

## 8. Cleanup, hazards, and how it fails

### 8.1 Every exit path

1. `tgen_walk_disarm()` — normal exit, error exit, signal handler. A leaked
   `walk_en` is the next process's problem, and it is silent.
2. `tgen_ext_flush_host()` after any `RD_SHARED` / `RD_OWNED` run, **before**
   the window is freed. Device-held copies of host memory whose pages get
   recycled are a coherence hazard, not a tidiness issue. `RD_NC` allocates
   nothing and needs no flush.
3. `sync` after each cell — a host reset eats the last ~30 s of page cache.

### 8.2 Hard rules

- **V0 is host-attached DRAM only:** `target_hdm = 0`, `d2h_bypass = 0`. The
  probe should refuse a window that falls inside the HDM range (compare against
  `hdm_discover`). Misdriving `a{r,w}user[5]` wedges the DCOH MSHR and only a
  power cycle recovers; unmanaged device bias is the prime suspect in the
  four host hard-resets. Pointing the
  walker at HDM is a separate design with its own safety argument.
- **Node 1 / DIMMA1 ritual** (default `--node 1`): db-free boot,
  `sudo ras-mc-ctl --errors` before, runner scripts in the repo (never `/tmp`),
  `sync` per cell, `sudo ipmitool sel list | tail` after. See the root
  `CLAUDE.md` gotchas.
- **Prefetchers off** for the map measurement core (`exp_init` does this and
  records `msr_1a4_before_run`). Device traffic itself is unaffected.
- **Do not read `STATUS`/`ADDR_RB`/`ACC` during an `ISSUE` run.** They cross
  domains unsynchronized and are quasi-static by protocol; a mid-run read is
  torn. Valid window: after completion (ACK included), before the next `START`.
- **No unified CLST trace while two ports issue** — the existing
  `two_port_run && global_running` refusal. The witness is PMON, not the trace.

### 8.3 Failure decode

| Symptom | Meaning | Where to look |
|---|---|---|
| `TGEN_WALK_ID` = 0 | old bitstream (`0x400` is `SLAVE_NONE`) | `avmm_check_version` `TIMESTAMP`; rebuild + reflash |
| bank readback mismatch | writes dropped (same cause), or a mask with bits outside `[51:6]` | compare against the RAZ/WI mask `0x000F_FFFF_FFFF_FFC0` |
| `plat_walk_solve` = −1 | map not linear / set range unverified | re-measure the map; expected on a non-SNC boot |
| `plat_walk_verify` fails | **the solver is wrong** — the one silent failure mode | unit test; never take it to hardware |
| `SHADOW_FREE` `acc` wrong, `cnt` right | tree/latch problem (mask truncation, `gray` wiring, wrap) | `SHADOW_STEP` to find the first differing `i` |
| `cnt != TIMES` | FSM / counter path | `TGEN_DBG_COUNTERS`, BSTAT |
| `SHADOW_STEP` times out | STEP pulse dropped (engine not in `EXEC_REQ`) | `TGEN_DBG_STATE`; confirm the launch was non-blocking |
| `TGEN_STATUS_REFUSED` | a guard row (`fpga_spec.md` §4.13.7) | host `tgen_walk_validate()` should have caught it first — if it did not, the two tables have diverged |
| witness: several CHAs light | G0 uncalibrated, or the map is stale (page changed / reboot) | run G0; compare `base_pa` |
| witness: target CHA below `len` | DCOH hits swallowed later laps | use `RD_NC` for witness rows |
| a plain stride task walks a scattered set | leaked sticky `walk_en` | `tgen_walk_disarm()`; audit the launch path that forgot to write CTRL |

---

## 9. Worked example (demonstration values)

The numbers below are the spec's demonstration vectors — **not** measured map
values. They are what `tests/unit/plat_walk_test.c` pins and what the shadow
ladder can use on any bitstream, since a shadow run never puts them on the wire.

Window `0x1_8000_0000`, `cha(window) = 4`, `delta[17…29] = 1,2,4,8,3,5,0,9,6,F,A,C,1`,
set field PA[16:6]. Target **CHA 7, set 3** ⇒ pivots at bits 17–20, `m = 9`:

```
K0 = 0x0026_0000   K1 = 0x004A_0000   K2 = 0x0080_0000
K3 = 0x0112_0000   K4 = 0x020C_0000   K5 = 0x041E_0000
K6 = 0x0814_0000   K7 = 0x1018_0000   K8 = 0x2002_0000
a0 = 0x1_800C_00C0
```

Program port 1 for a 25-address Gray-order `RdCurr` walk:

```
BAR + 0x0500        = 0x0000_0001_800C_00C0     TGEN_WALK_BASE
BAR + 0x0508 … 0x0548 = K0 … K8                 TGEN_WALK_BASIS_0..8  (0x08 + 8*j)
BAR + 0x0550 … 0x0580 = 0                       TGEN_WALK_BASIS_9..15
BAR + 0x0588        = 0x093                     CTRL: m=9, ISSUE, gray, en
BAR + 0x0200        = a0                        TGEN_ADDRESS  (kept consistent)
BAR + 0x0220        = 25                        TGEN_TIMES
BAR + 0x0228        = 64                        TGEN_STRIDE
BAR + 0x0230        = 0x0                       TGEN_CACHE_HINT (read, RD_NC)
BAR + 0x0218        = 0                         TGEN_MODE
BAR + 0x0280        = 1                         TGEN_DATA_FRAME_VALID
```

> **Port 1 is the `0x0500` bank, not `0x0400`.** `TGEN_WALK_BANK(p) =
> 0x0400 + 0x100 * p` (§4.13.1), the CSR decodes `bank = address[8]`, and
> `traffic_generator_axi.sv` wires `walk_bank[1]` to the `aximm1` engine.
> Corrected 2026-08-22 — this block previously listed the `0x0400` offsets
> under a "program port 1" heading. Programming bank 0 and then launching with
> `DATA_FRAME_VALID` (which is `LAUNCH_LEGACY`, and always takes bank 1) leaves
> port 1's `walk_en` at whatever it already was: the task completes, issues 25
> requests from `TGEN_ADDRESS` in stride order, and reports SUCCESS. That is
> the exact silent degradation the capability gate and the readback compare
> exist to prevent, which is why it is worth a note rather than a quiet edit.

Emitted, in Gray order: `a0, a0^K0, a0^K0^K1, a0^K1, a0^K1^K2, …` — 25
addresses, all distinct, all `cha = 7`, `set = 3`.

`CTRL = 0x093` decodes as `m = 9` (`9 << 4`), `run_mode = ISSUE` (`0 << 2`),
`gray = 1`, `en = 1`.

---

## 10. Where the code goes, and the test ladder

| Layer | File | Contents |
|---|---|---|
| L0 | `include/platform/plat_walk.h`, `src/platform/plat_walk.c` **(done)** | §3 — solver, golden, digest, verify, split, print. Pure. |
| L0 | `src/platform/plat_addr_map.c` (modify) | `plat_addr_map_measure()` — promote the existing in-probe map measurement into the one L0 implementation |
| L1 | [`include/device/traffic_generator.h`](../include/device/traffic_generator.h), `src/device/traffic_generator.c` **(done)** | §4 — register mirror, `tgen_walk_*`, `tgen_config_t.walk`, CTRL on every launch path (`tgen_walk_arm()` inside `tgen_run_timed()` and `tgen_write_cfg_regs()`), disarm in `pressure_disarm()` and the owner-death guard |
| L3 | `src/experiments/device_cha_set_walker/` (new) | `walker_probe.c` + the four-section `README.md` + `module.mk` |
| tests | `tests/unit/plat_walk_test.c` **(done)**, `tests/unit/tgen_abi_test.c` **(done)** | solver on the demo vectors and 1000 synthetic maps, golden/digest properties, the ACC collision rates of §6.3, split, `pack_ctrl`/`unpack_id`/`unpack_status`, the whole validate table |
| tests | `tests/smoke/tgen_walk_shadow_test.c` (new) | the §6.4 ladder; `tgen_smoke_common.h` verdicts; recovery ladder starts with `tgen_walk_disarm()` |
| doc | [`fpga_spec.md` §4.13](fpga_spec.md), this file, `doc/closed_issues/device_cha_set_walker/README.md` | contract, guide, results |

Milestones (each green before the next). The verification methodology — what
each tier proves, what it **cannot** prove, and the M2 ladder's per-rung
criteria — is
`doc/specs/done/2026-08-22-device-cha-set-walker-test-ds.zh.md`:

| | Needs | Content |
|---|---|---|
| **M0** | nothing | `plat_walk` + ABI unit tests; `make check` green — **DONE 2026-08-22** |
| **M1** | Verilator | `fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/sim/traffic_generator/run_verilator.sh` — K-family plus zero regression on the S/P/R/B/W families. **Currently green: K 13/13.** |
| **M2** | a bitstream with the walker | `tests/smoke/tgen_walk_shadow_test` — §6.4 ladder |
| **M3** | bitstream + PMON + root | `walker_probe`: G0 calibration, then the witness matrix |
| **M4** | — | the first consumer (device fills an SF/HitMe set) — its own design doc |

---

## 11. Limits to keep in the README's blind-spots section

1. **Addresses are not ascending and have no DRAM locality.** Family members
   under a CHA×set constraint are ≥ 128 KiB apart; row locality does not exist
   in this stream. Gray vs binary order does not change that.
2. **Linearity is a measured assumption.** Everything rests on
   `plat_addr_map.linear == 1`. On a non-SNC boot the slice count is not a power
   of two, the XOR form degenerates, and the solver refuses.
3. **A bank is valid inside exactly one 1 GiB window.** Different page, reboot,
   or SNC-mode change ⇒ every mask is void. `plat_addr_cha_of()` enforces the
   window by comparing `base_pa`; a probe loading a saved map must compare it too.
4. **`m ≤ 16` is a hard ceiling.** With the set left free, `m_full ≈ 20` on this
   rig, so one launch covers 1/16 of a CHA; whole-CHA coverage needs repeated
   launches with different `BASE`.
5. **The solver is the only silent failure mode.** Hence two independent gates:
   the predicate sweep plus a real-machine spot check (`plat_walk_verify`), and
   the golden-model comparison (`SHADOW_STEP`, and `ACC` at a discriminating
   length).
6. **The witness resolves CHA, not set** (§7).
7. **"Device requests hash to the same slice map as host requests" is an
   assumption**, discharged by the G0 calibration on one known line — not by
   the walker itself.
8. **`ACC` is not a cryptographic digest**, and it is degenerate over complete
   families (§6.3).
9. **Write hints are permitted but untested** in `ISSUE`; the pattern
   increments independently of the address family, and the write-back traffic's
   effect on the witness is unknown.
10. **No slot rotation in V0**: one bank per port per launch. Crossing windows
    or exceeding `2^m` means re-launching from the host (µs-scale), or using
    pressure wrap to keep circling one family.
