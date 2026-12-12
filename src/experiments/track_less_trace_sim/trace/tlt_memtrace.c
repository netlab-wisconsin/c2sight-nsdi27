/* tlt_memtrace.c -- QEMU TCG plugin: the track-less trace producer.
 *
 * Design spec:     doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md section 3.1
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md sections 0.2-0.4, Task 4
 *
 * One record per successful guest load/store inside the ROI, plus fence,
 * syscall and ROI-marker records, written as one zstd stream through the
 * container library the trace tool and the simulator loader also use.  Three
 * files come out of a run: trace.tlt.zst, pcs.csv and plugin_counts.kv.
 *
 * Single vCPU only.  A second vCPU sets vcpus_multi_seen and gate G-T1 then
 * fails the whole trace, because nothing here is synchronised.
 *
 * Written against the QEMU 8.2.2 plugin API:
 *   qemu_plugin_insn_data(insn)                       returns a pointer
 *                                                     (9.0+: copy-out, 3 args)
 *   qemu_plugin_register_vcpu_insn_exec_inline(insn, op, ptr, imm)
 *                                                     (9.0+: _per_vcpu)
 * and against no other library: NOT glib (libglib2.0-dev is not installed on
 * this box and qemu-plugin.h 8.2.2 does not need it), so the pc index is the
 * tlt_map from tlt_format.h and the pc table is a realloc-grown array.
 *
 * ---------------------------------------------------------------------------
 * instruction_seq and the two callback groups
 *
 * instruction_seq is a global counter incremented by an inline ADD_U64 that
 * QEMU injects into every translated instruction.  A memory callback fires
 * from inside the instruction body, i.e. after that inline op, so it reads
 * g_insn_count - 1.  The head-of-instruction UDATA callbacks (marker, fence)
 * are a DIFFERENT group: in QEMU 8.2's plugin_gen.c the inline ops and the
 * udata callbacks of one instruction are two separate injected groups whose
 * relative order is fixed by the code generator, not by the order this plugin
 * registers them in.  Guessing wrong puts every ROI boundary off by one.
 *
 * So it is measured, once, at run time: the first instruction the plugin ever
 * translates gets a second inline op (into g_probe) and calib_cb.  On its
 * first execution calib_cb latches whether the inline op had already run.
 * Both the answer (udata_after_inline) and the "a marker fired before the
 * calibration" escape hatch (calib_late) go into plugin_counts.kv, so the
 * manifest witnesses which order this QEMU build used.
 * ------------------------------------------------------------------------ */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <qemu-plugin.h>

#include "tlt_format.h"
#include "tlt_io.h"

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

enum { ROI_MODE_MARKER = 1, ROI_MODE_COUNT = 2 };
enum { ROI_OFF = 0, ROI_ON = 1, ROI_DONE = 2 };

#define SYS_MAX    512      /* syscall numbers above this share the last bucket */
#define PATH_CAP   4096
#define INSN_BYTES 15       /* the x86_64 architectural maximum instruction length */

struct pc_ent {
    uint64_t pc;
    uint8_t  len, cls, fence;
    uint8_t  bytes[INSN_BYTES];
};

/* --- instruction counter and its calibration ------------------------------ */

static uint64_t g_insn_count;          /* inline-incremented once per executed insn */
static uint64_t g_probe;               /* inline-incremented by the calibration insn only */
static int      g_udata_after_inline = 1;   /* assumed until calib_cb measures it */
static int      g_calib_done, g_calib_armed;
static int      g_stopped;             /* a second vCPU appeared: record nothing more */
static uint64_t g_calib_late;          /* a head-of-insn cb fired before calib_cb: must be 0 */

/* --- output --------------------------------------------------------------- */

static struct tlt_writer *g_w;
static char *g_out;
static int   g_zstd = 3;

/* --- ROI ------------------------------------------------------------------ */

static int      g_roi_mode  = ROI_MODE_MARKER;
static int      g_roi_state = ROI_OFF;
static uint64_t g_roi_skip, g_roi_count = 1, g_roi_start, g_roi_end = UINT64_MAX;
static uint64_t g_pairs_seen, g_roi_first_seq, g_roi_last_seq, g_last_seq;
static int      g_roi_complete, g_multi_vcpu;

/* --- census --------------------------------------------------------------- */

static uint64_t g_kind_cnt[TLT_K_N], g_cls_cnt[TLT_C_N], g_fence_cnt[4];
static uint64_t g_size_hist[8], g_op_cnt[2], g_sys[SYS_MAX];
static uint64_t g_mmap_file, g_pc_rebytes;
static uint64_t g_seq_backward;        /* a record whose seq went backwards: must be 0 */
static uint64_t g_shift_overflow;      /* an access wider than 128 B: must be 0 */

/* --- static instruction table --------------------------------------------- */

static struct tlt_map g_pc_index;      /* guest pc -> pc_id + 1 */
static struct pc_ent *g_pcs;
static size_t         g_pc_n, g_pc_cap;

/* ---------------------------------------------------------------- helpers */

/* A trace that silently truncates is worse than a crash: the simulator would
 * happily consume the short prefix and nothing downstream could tell. */
static void die(const char *what)
{
    fprintf(stderr, "tlt_memtrace: %s\n", what);
    abort();
}

static int join_path(char *buf, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(buf, cap, "%s/%s", dir, name);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* -------------------------------------------------------- record emission */

static void rec_put(const struct tlt_rec *r)
{
    if (tlt_writer_put(g_w, r)) die("writing a record to trace.tlt.zst failed");
    g_kind_cnt[TLT_META_KIND(r->meta)]++;
}

static void note_seq(uint64_t seq)
{
    if (seq < g_last_seq) g_seq_backward++;
    g_last_seq = seq;
}

static void emit_abs(unsigned kind, uint64_t seq, uint32_t pc_id)
{
    struct tlt_rec r = { .addr = seq, .insn_delta = 0,
                         .meta = tlt_meta(pc_id, 0, 0, kind) };
    rec_put(&r);
    note_seq(seq);
}

/* A forward delta, or an absolute ESCAPE when the delta will not fit -- and
 * also when it would have to run backwards, which cannot happen on a good
 * trace but must not be allowed to wrap into a huge positive delta. */
static void emit_rel(uint64_t addr, uint32_t meta, uint64_t seq)
{
    uint64_t d = seq - g_last_seq;
    if (seq < g_last_seq || d > UINT32_MAX) {
        emit_abs(TLT_K_ESCAPE, seq, 0);     /* note_seq() counts the backward step */
        d = 0;
    }
    struct tlt_rec r = { .addr = addr, .insn_delta = (uint32_t)d, .meta = meta };
    rec_put(&r);
    note_seq(seq);
}

/* ------------------------------------------------------- sequence numbers */

/* The instruction whose BODY is running.  Memory callbacks and the linux-user
 * syscall callback both fire from inside the translated instruction, after the
 * head-of-instruction inline op has already counted it. */
static inline uint64_t body_seq(void)
{
    return g_insn_count ? g_insn_count - 1u : 0u;
}

/* The instruction a head-of-instruction UDATA callback belongs to.  See the
 * file header: which side of the inline op these run on is measured, not
 * assumed. */
static inline uint64_t insn_seq(void)
{
    if (!g_calib_done) {
        /* Impossible in practice -- the first instruction the plugin
         * translates is the first one it executes, and it carries calib_cb --
         * but a wrong seq must never pass unwitnessed. */
        g_calib_late++;
        return body_seq();
    }
    return g_udata_after_inline ? body_seq() : g_insn_count;
}

/* Every structure this plugin owns -- the writer, the pc table, the maps, the
 * counters -- is unsynchronised, because the frozen capture environment is
 * single-threaded (section 0.1: thread_id 0, address_space_id 0).  QEMU
 * linux-user makes one vCPU per guest thread, so a second vCPU does not merely
 * make the trace wrong, it races the writer while it is being written.  Noting
 * it in vcpus_multi_seen and carrying on would leave a corrupt file for gate
 * G-T1 to judge; refusing when the thread appears leaves no file to misread. */
static void vcpu_init_cb(qemu_plugin_id_t id, unsigned int vcpu_index)
{
    (void)id;
    if (vcpu_index == 0) return;
    /* Section 0.1's contract is "set vcpus_multi_seen, let gate G-T1 declare
     * the trace invalid", and that is kept: the flag is set and at_exit still
     * writes plugin_counts.kv, so the evidence survives.  What is added is
     * WHEN.  A vCPU init callback runs before that vCPU executes any guest
     * code, so stopping here means the second thread's callbacks never reach
     * the writer, the pc table or the maps -- none of which is synchronised.
     * Setting the flag from inside the memory callback instead, as the sheet's
     * reference does, records the fact only after the race has already run. */
    g_multi_vcpu = 1;
    g_stopped = 1;
    fprintf(stderr, "tlt_memtrace: vcpu %u started -- this plugin records "
                    "single-threaded guests only (plan section 0.1). Recording "
                    "stopped; the trace will fail gate G-T1.\n", vcpu_index);
}

static void calib_cb(unsigned int vcpu, void *ud)
{
    (void)vcpu; (void)ud;
    if (g_stopped || g_calib_done) return;
    g_udata_after_inline = (g_probe != 0);
    g_calib_done = 1;
}

/* -------------------------------------------------------------------- ROI */

static void roi_begin(uint64_t seq, uint32_t pc_id)
{
    g_roi_state = ROI_ON;
    g_roi_first_seq = seq;
    emit_abs(TLT_K_ROI_BEGIN, seq, pc_id);
}

static void roi_end(uint64_t seq, uint32_t pc_id, int complete)
{
    emit_abs(TLT_K_ROI_END, seq, pc_id);
    g_roi_last_seq = seq;
    g_roi_state = ROI_DONE;
    g_roi_complete = complete;
}

/* roi=count: the boundaries are instruction numbers, so they are tested on
 * every callback that carries one.  An instruction between roi_end and the
 * next access simply moves the close to that access; no record past roi_end is
 * ever written, because the state flips before the record is emitted. */
static void roi_count_step(uint64_t seq)
{
    if (g_roi_state == ROI_OFF && seq >= g_roi_start) roi_begin(g_roi_start, 0);
    if (g_roi_state == ROI_ON  && seq >  g_roi_end)   roi_end(g_roi_end, 0, 1);
}

/* -------------------------------------------------------------- callbacks */

static void mem_cb(unsigned int vcpu, qemu_plugin_meminfo_t info,
                   uint64_t vaddr, void *ud)
{
    if (vcpu) g_multi_vcpu = 1;
    if (g_stopped) return;

    uint64_t seq = body_seq();
    if (g_roi_mode == ROI_MODE_COUNT) roi_count_step(seq);
    if (g_roi_state != ROI_ON) return;

    /* size_log2 is a three-bit field.  Masking a wider access down would make
     * a 256 B vector look like a 1 B store and let gate G-T5 pass on a capture
     * environment that was not the frozen one, so clamp instead and count it. */
    unsigned sz = qemu_plugin_mem_size_shift(info);
    if (sz > 7u) { g_shift_overflow++; sz = 7u; }

    unsigned op = qemu_plugin_mem_is_store(info) ? (unsigned)TLT_OP_W
                                                 : (unsigned)TLT_OP_R;
    uint32_t pc_id = (uint32_t)(uintptr_t)ud;

    emit_rel(vaddr, tlt_meta(pc_id, sz, op, TLT_K_MEM), seq);
    g_size_hist[sz]++;
    g_op_cnt[op]++;
    g_cls_cnt[g_pcs[pc_id].cls]++;
}

static void marker_cb(unsigned int vcpu, void *ud)
{
    if (vcpu) g_multi_vcpu = 1;
    if (g_stopped) return;
    if (g_roi_mode != ROI_MODE_MARKER) return;

    uint32_t pc_id = (uint32_t)(uintptr_t)ud;
    int begin = g_pcs[pc_id].cls == TLT_C_MARKER_BEGIN;
    uint64_t seq = insn_seq();

    if (begin) {
        if (g_roi_state == ROI_OFF && g_pairs_seen == g_roi_skip)
            roi_begin(seq, pc_id);
        else if (g_roi_state == ROI_ON)
            emit_abs(TLT_K_ROI_BEGIN, seq, pc_id);              /* inner boundary */
    } else {
        /* g_pairs_seen stops advancing once the ROI closes, so on a successful
         * capture roi_pairs_seen_total SATURATES at roi_skip + roi_count and is
         * not the run's whole-run pair count.  That is the execution sheet's
         * own state machine (plan Task 4 Step 2) and its pre-registered value
         * (plan Task 5's `roi_pairs_seen_total == 2` for a two-pair run), so it
         * stays.  G-T6 is unaffected either way: a run that never reaches
         * roi_skip + roi_count leaves the ROI OFF, where every pair IS counted,
         * which is exactly the case the gate has to catch. */
        if (g_roi_state == ROI_ON) {
            g_pairs_seen++;
            if (g_pairs_seen == g_roi_skip + g_roi_count) roi_end(seq, pc_id, 1);
            else emit_abs(TLT_K_ROI_END, seq, pc_id);           /* inner boundary */
        } else if (g_roi_state == ROI_OFF) {
            g_pairs_seen++;
        }
    }
}

static void fence_cb(unsigned int vcpu, void *ud)
{
    if (vcpu) g_multi_vcpu = 1;
    if (g_stopped) return;

    uint32_t pc_id = (uint32_t)(uintptr_t)ud;
    uint64_t seq = insn_seq();
    if (g_roi_mode == ROI_MODE_COUNT) roi_count_step(seq);
    if (g_roi_state != ROI_ON) return;

    unsigned ft = g_pcs[pc_id].fence;
    emit_rel(0, tlt_meta(pc_id, ft, 0, TLT_K_FENCE), seq);
    g_fence_cnt[ft & 3u]++;
}

static void sys_cb(qemu_plugin_id_t id, unsigned int vcpu, int64_t num,
                   uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                   uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8)
{
    (void)id; (void)a1; (void)a2; (void)a3; (void)a5; (void)a6; (void)a7; (void)a8;
    if (vcpu) g_multi_vcpu = 1;
    if (g_stopped) return;
    /* Same boundary test the memory and fence callbacks make.  Without it a
     * syscall issued after roi_end could still be written in count mode, and
     * the closing ROI_END would then step instruction_seq backwards over it. */
    if (g_roi_mode == ROI_MODE_COUNT) roi_count_step(body_seq());
    if (g_roi_state != ROI_ON) return;

    emit_rel((uint64_t)num, tlt_meta(0, 0, 0, TLT_K_SYSCALL), body_seq());
    g_sys[(num >= 0 && num < SYS_MAX) ? (size_t)num : SYS_MAX - 1]++;
    if (num == 9 && !(a4 & 0x20)) g_mmap_file++;      /* mmap without MAP_ANONYMOUS */
}

/* ------------------------------------------------------------ translation */

/* pc -> pc_id, assigned in first-translation order.  The instruction bytes
 * are only valid for the duration of this translate callback, so they are
 * copied here and never referenced again. */
static uint32_t pc_intern(uint64_t pc, const uint8_t *bytes, size_t len)
{
    uint8_t n = (uint8_t)(len > INSN_BYTES ? INSN_BYTES : len);
    uint64_t v = 0;

    if (tlt_map_get(&g_pc_index, pc, &v)) {
        uint32_t id = (uint32_t)(v - 1u);
        struct pc_ent *e = &g_pcs[id];
        /* Same pc, different bytes: a JIT or self-modifying guest.  The id is
         * stable, the first-seen bytes stay, the event is counted. */
        if (e->len != n || memcmp(e->bytes, bytes, n)) g_pc_rebytes++;
        return id;
    }

    if (g_pc_n > TLT_PC_ID_MAX) die("pc_id overflow: more than 2^24 distinct PCs");
    if (g_pc_n == g_pc_cap) {
        size_t nc = g_pc_cap ? g_pc_cap * 2 : 4096;
        struct pc_ent *np = (struct pc_ent *)realloc(g_pcs, nc * sizeof *np);
        if (!np) die("out of memory growing the pc table");
        g_pcs = np;
        g_pc_cap = nc;
    }

    struct pc_ent *e = &g_pcs[g_pc_n];
    unsigned ft = 0;
    memset(e, 0, sizeof *e);
    e->pc = pc;
    e->len = n;
    memcpy(e->bytes, bytes, n);
    e->cls = (uint8_t)tlt_classify(bytes, len, &ft);
    e->fence = (uint8_t)ft;

    uint32_t id = (uint32_t)g_pc_n++;
    if (tlt_map_put(&g_pc_index, pc, (uint64_t)id + 1u) < 0)
        die("cannot index a guest pc");
    return id;
}

static void tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    (void)id;
    size_t n = qemu_plugin_tb_n_insns(tb);

    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);

        qemu_plugin_register_vcpu_insn_exec_inline(insn, QEMU_PLUGIN_INLINE_ADD_U64,
                                                   &g_insn_count, 1);
        /* The very first instruction the plugin ever sees carries the
         * calibration pair as well; calib_cb is registered before any other
         * udata callback on that instruction, so it latches first. */
        if (!g_calib_armed) {
            g_calib_armed = 1;
            qemu_plugin_register_vcpu_insn_exec_inline(insn, QEMU_PLUGIN_INLINE_ADD_U64,
                                                       &g_probe, 1);
            qemu_plugin_register_vcpu_insn_exec_cb(insn, calib_cb,
                                                   QEMU_PLUGIN_CB_NO_REGS, NULL);
        }

        const uint8_t *bytes = (const uint8_t *)qemu_plugin_insn_data(insn);
        uint32_t pc_id = pc_intern(qemu_plugin_insn_vaddr(insn), bytes,
                                   qemu_plugin_insn_size(insn));
        uint8_t cls = g_pcs[pc_id].cls;
        void *ud = (void *)(uintptr_t)pc_id;

        if (cls == TLT_C_MARKER_BEGIN || cls == TLT_C_MARKER_END)
            qemu_plugin_register_vcpu_insn_exec_cb(insn, marker_cb,
                                                   QEMU_PLUGIN_CB_NO_REGS, ud);
        else if (cls == TLT_C_FENCE)
            qemu_plugin_register_vcpu_insn_exec_cb(insn, fence_cb,
                                                   QEMU_PLUGIN_CB_NO_REGS, ud);

        qemu_plugin_register_vcpu_mem_cb(insn, mem_cb, QEMU_PLUGIN_CB_NO_REGS,
                                         QEMU_PLUGIN_MEM_RW, ud);
    }
}

/* ----------------------------------------------------------------- atexit */

static void write_pcs_csv(void)
{
    char path[PATH_CAP];
    if (join_path(path, sizeof path, g_out, "pcs.csv")) die("out= path is too long");

    FILE *f = fopen(path, "w");
    if (!f) die("cannot create pcs.csv");
    fputs("pc_id,pc,insn_len,class,bytes_hex\n", f);
    for (size_t i = 0; i < g_pc_n; i++) {
        const struct pc_ent *e = &g_pcs[i];
        fprintf(f, "%zu,0x%" PRIx64 ",%u,%s,",
                i, e->pc, (unsigned)e->len, tlt_class_name[e->cls]);
        for (unsigned k = 0; k < e->len; k++) fprintf(f, "%02x", e->bytes[k]);
        fputc('\n', f);
    }
    if (fclose(f)) die("writing pcs.csv failed");
}

static void write_counts_kv(uint64_t records, uint64_t fnv)
{
    char path[PATH_CAP];
    if (join_path(path, sizeof path, g_out, "plugin_counts.kv"))
        die("out= path is too long");

    FILE *f = fopen(path, "w");
    if (!f) die("cannot create plugin_counts.kv");

    fprintf(f, "format_version=%u\n", TLT_FORMAT_VERSION);
    fprintf(f, "records_total=%" PRIu64 "\n", records);
    for (int k = 0; k < TLT_K_N; k++)
        fprintf(f, "records_%s=%" PRIu64 "\n", tlt_kind_name[k], g_kind_cnt[k]);

    fprintf(f, "roi_mode=%s\n", g_roi_mode == ROI_MODE_MARKER ? "marker" : "count");
    fprintf(f, "roi_skip=%" PRIu64 "\nroi_count=%" PRIu64 "\n", g_roi_skip, g_roi_count);
    fprintf(f, "roi_start=%" PRIu64 "\nroi_end=%" PRIu64 "\n", g_roi_start, g_roi_end);
    fprintf(f, "roi_pairs_seen_total=%" PRIu64 "\n", g_pairs_seen);
    fprintf(f, "roi_first_instruction_seq=%" PRIu64 "\n", g_roi_first_seq);
    fprintf(f, "roi_last_instruction_seq=%" PRIu64 "\n", g_roi_last_seq);
    fprintf(f, "roi_complete=%d\nroi_state=%d\n", g_roi_complete, g_roi_state);

    fprintf(f, "instructions_total=%" PRIu64 "\n", g_insn_count);
    fprintf(f, "vcpus_multi_seen=%d\n", g_multi_vcpu);
    fprintf(f, "pc_table_rows=%zu\n", g_pc_n);
    fprintf(f, "pc_rebytes=%" PRIu64 "\n", g_pc_rebytes);
    fprintf(f, "payload_fnv1a64=0x%016" PRIx64 "\n", fnv);

    for (int c = 0; c < TLT_C_N; c++)
        fprintf(f, "class_%s=%" PRIu64 "\n", tlt_class_name[c], g_cls_cnt[c]);
    fprintf(f, "fence_l=%" PRIu64 "\nfence_m=%" PRIu64 "\nfence_s=%" PRIu64 "\n",
            g_fence_cnt[TLT_FENCE_L], g_fence_cnt[TLT_FENCE_M], g_fence_cnt[TLT_FENCE_S]);
    for (int s = 0; s < 8; s++)
        fprintf(f, "size_%u=%" PRIu64 "\n", 1u << s, g_size_hist[s]);
    fprintf(f, "op_r=%" PRIu64 "\nop_w=%" PRIu64 "\n", g_op_cnt[TLT_OP_R], g_op_cnt[TLT_OP_W]);
    fprintf(f, "mmap_file_in_roi=%" PRIu64 "\n", g_mmap_file);
    for (int s = 0; s < SYS_MAX; s++)
        if (g_sys[s]) fprintf(f, "syscall_%d=%" PRIu64 "\n", s, g_sys[s]);

    /* Self-witnesses.  udata_after_inline says which callback order this QEMU
     * build used; the other three must all be 0 on a good trace. */
    fprintf(f, "udata_after_inline=%d\ncalib_late=%" PRIu64 "\n",
            g_udata_after_inline, g_calib_late);
    fprintf(f, "seq_backward=%" PRIu64 "\naccess_shift_overflow=%" PRIu64 "\n",
            g_seq_backward, g_shift_overflow);

    if (fclose(f)) die("writing plugin_counts.kv failed");
}

static void at_exit_cb(qemu_plugin_id_t id, void *ud)
{
    (void)id; (void)ud;

    /* The process left the ROI open.  Close it so the stream still ends with a
     * ROI_END, and record that it was not the ROI that was asked for: gate
     * G-T6 fails on roi_complete=0. */
    if (g_roi_state == ROI_ON) {
        uint64_t seq = body_seq();
        if (g_roi_mode == ROI_MODE_COUNT) {
            int complete = seq >= g_roi_end;
            roi_end(complete ? g_roi_end : seq, 0, complete);
        } else {
            roi_end(seq, 0, 0);
        }
    }

    uint64_t records = 0, fnv = 0;
    if (tlt_writer_close(g_w, &records, &fnv)) die("closing trace.tlt.zst failed");
    g_w = NULL;

    write_pcs_csv();
    write_counts_kv(records, fnv);
}

/* ---------------------------------------------------------------- install */

/* Plugin options are key=value, which plat_cli does not accept -- and a plugin
 * cannot link L0 code anyway, so this is the one place in the tree that parses
 * its own arguments. */
static int key_is(const char *arg, const char *eq, const char *name)
{
    size_t n = (size_t)(eq - arg);
    return strlen(name) == n && !strncmp(arg, name, n);
}

static int parse_u64(const char *s, uint64_t *out)
{
    char *end = NULL;
    if (s[0] == '-') return -1;                 /* strtoull would wrap it */
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (end == s || *end != '\0' || errno == ERANGE) return -1;
    *out = (uint64_t)v;
    return 0;
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    if (info->system_emulation) {
        fprintf(stderr, "tlt_memtrace: linux-user only\n");
        return -1;
    }

    for (int i = 0; i < argc; i++) {
        const char *arg = argv[i];
        const char *eq  = strchr(arg, '=');
        if (!eq || eq == arg || eq[1] == '\0') {
            fprintf(stderr, "tlt_memtrace: bad arg %s (want key=value)\n", arg);
            return -1;
        }
        const char *val = eq + 1;

        if (key_is(arg, eq, "out")) {
            free(g_out);
            g_out = strdup(val);
            if (!g_out) { fprintf(stderr, "tlt_memtrace: out of memory\n"); return -1; }
        } else if (key_is(arg, eq, "roi")) {
            if      (!strcmp(val, "marker")) g_roi_mode = ROI_MODE_MARKER;
            else if (!strcmp(val, "count"))  g_roi_mode = ROI_MODE_COUNT;
            else {
                fprintf(stderr, "tlt_memtrace: roi=%s is neither marker nor count\n", val);
                return -1;
            }
        } else if (key_is(arg, eq, "roi_skip")  || key_is(arg, eq, "roi_count") ||
                   key_is(arg, eq, "roi_start") || key_is(arg, eq, "roi_end")  ||
                   key_is(arg, eq, "zstd")) {
            uint64_t v = 0;
            if (parse_u64(val, &v)) {
                fprintf(stderr, "tlt_memtrace: %.*s wants a number, got %s\n",
                        (int)(eq - arg), arg, val);
                return -1;
            }
            if      (key_is(arg, eq, "roi_skip"))  g_roi_skip  = v;
            else if (key_is(arg, eq, "roi_count")) g_roi_count = v;
            else if (key_is(arg, eq, "roi_start")) g_roi_start = v;
            else if (key_is(arg, eq, "roi_end"))   g_roi_end   = v;
            else {
                if (v > 22) {
                    fprintf(stderr, "tlt_memtrace: zstd=%s is not a level 0..22\n", val);
                    return -1;
                }
                g_zstd = (int)v;
            }
        } else {
            fprintf(stderr, "tlt_memtrace: unknown arg %.*s\n", (int)(eq - arg), arg);
            return -1;
        }
    }

    if (!g_out) {
        fprintf(stderr, "tlt_memtrace: need out=<dir>\n");
        return -1;
    }
    if (g_roi_mode == ROI_MODE_MARKER && g_roi_count == 0) {
        fprintf(stderr, "tlt_memtrace: roi=marker needs roi_count>=1\n");
        return -1;
    }
    if (g_roi_mode == ROI_MODE_COUNT && g_roi_start > g_roi_end) {
        fprintf(stderr, "tlt_memtrace: roi_start=%" PRIu64 " is past roi_end=%" PRIu64 "\n",
                g_roi_start, g_roi_end);
        return -1;
    }

    struct tlt_header h;
    tlt_header_init(&h, TLT_FLAG_SINGLE_THREAD |
                    (g_roi_mode == ROI_MODE_MARKER ? TLT_FLAG_ROI_MARKER
                                                   : TLT_FLAG_ROI_COUNT));

    char path[PATH_CAP];
    if (join_path(path, sizeof path, g_out, "trace.tlt.zst")) {
        fprintf(stderr, "tlt_memtrace: out= path is too long\n");
        return -1;
    }
    g_w = tlt_writer_open(path, &h, g_zstd);
    if (!g_w) {
        fprintf(stderr, "tlt_memtrace: cannot open %s\n", path);
        return -1;
    }
    if (tlt_map_init(&g_pc_index, 4096) < 0) {
        fprintf(stderr, "tlt_memtrace: out of memory\n");
        tlt_writer_close(g_w, NULL, NULL);   /* the atexit cb is not registered yet */
        g_w = NULL;
        return -1;
    }

    qemu_plugin_register_vcpu_init_cb(id, vcpu_init_cb);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans);
    qemu_plugin_register_vcpu_syscall_cb(id, sys_cb);
    qemu_plugin_register_atexit_cb(id, at_exit_cb, NULL);
    return 0;
}
