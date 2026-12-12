/* Device write -> first host load, without intervening flush or target read.
 * Design: doc/specs/2026-09-12-partial-write-postread-ds.zh.md
 * Results belong to doc/opened_issues/partial_write_postread/README.md.
 */
#include <immintrin.h>
#include <inttypes.h>
#include <numa.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exp.h"
#include "device/traffic_generator.h"
#include "device/hdm_discover.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#define N 64
#define OLD UINT64_C(0x1111111111111111)
#define HELD UINT64_C(0x2222222222222222)
#define NEW UINT64_C(0xa5a5a5a5a5a5a5a5)
static int cpu = 36, node = 1, rounds = 16, seed = 20260912;
static const char *bdf = "0000:bd:00.1";
static const plat_opt_t opts[] = {
    {"cpu", PLAT_OPT_INT, &cpu, "host holder and probe CPU"},
    {"node", PLAT_OPT_INT, &node, "host DRAM node"},
    {"rounds", PLAT_OPT_INT, &rounds, "fresh builds per arm"},
    {"seed", PLAT_OPT_INT, &seed, "deterministic shuffle seed"},
    {"bdf", PLAT_OPT_STR, &bdf, "device BDF"}, {0}
};
typedef struct { const char *name, *start; int held, dev, warm; uint8_t hint; uint64_t mask; } arm_t;
static const arm_t arms[] = {
    {"COLD", "I", 0, 0, 0, 0, UINT64_MAX},
    {"WARM", "E", 0, 0, 1, 0, UINT64_MAX},
    {"NC", "M", 1, 1, 0, TGEN_HINT_WR_NC, UINT64_C(0x7fffffffffffffff)},
    {"NCP", "M", 1, 1, 0, TGEN_HINT_WR_NC_PUSH, UINT64_C(0x7fffffffffffffff)},
    {"NCF", "M", 1, 1, 0, TGEN_HINT_WR_NC, UINT64_MAX},
    {"NCPF", "M", 1, 1, 0, TGEN_HINT_WR_NC_PUSH, UINT64_MAX},
    {"NC", "I", 0, 1, 0, TGEN_HINT_WR_NC, UINT64_C(0x7fffffffffffffff)},
    {"NCP", "I", 0, 1, 0, TGEN_HINT_WR_NC_PUSH, UINT64_C(0x7fffffffffffffff)},
    {"NCF", "I", 0, 1, 0, TGEN_HINT_WR_NC, UINT64_MAX},
    {"NCPF", "I", 0, 1, 0, TGEN_HINT_WR_NC_PUSH, UINT64_MAX},
};
#define NA ((int)(sizeof(arms)/sizeof(arms[0])))
static uint32_t rng;
static uint32_t next_rand(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static void shuffle(int *v, int n) {
    for (int i=0; i<n; i++) v[i]=i;
    for (int i=n-1; i>0; i--) { int j=(int)(next_rand()%(unsigned)(i+1)); int t=v[i];v[i]=v[j];v[j]=t; }
}
static volatile uint64_t sink;
static volatile uint64_t *line(plat_buf_t *b, int i) { return (volatile uint64_t *)((char *)b->base+i*64); }

/* Does not inspect target bytes after the device write. */
static int build(const arm_t *a, plat_buf_t *b, tgen_handle_t *h,
                 uint64_t *complete, uint64_t *pbeats) {
    for (int i=0;i<N;i++) {
        volatile uint64_t *p=line(b,i);
        for(int j=0;j<8;j++) p[j]=OLD;
        _mm_clflush((const void *)p);
    }
    _mm_mfence();
    if(a->held) {
        for(int i=0;i<N;i++) for(int j=0;j<8;j++) line(b,i)[j]=HELD;
        _mm_mfence();
    }
    if(a->warm) { for(int i=0;i<N;i++) sink ^= *line(b,i); _mm_lfence(); }
    if(a->dev) {
        if(tgen_pw_readback(h,1,NULL,pbeats)) return -1;
        tgen_config_t c={0};
        c.address=b->chunks[0].phys; c.times=N; c.stride=64;
        c.pattern=NEW; c.is_write=1; c.cache_hint=a->hint;
        c.wstrb=a->mask; c.skip_reset=1; c.target_hdm=0;
        tgen_batch_result_t r={0};
        if(tgen_dual_launch(h,&c,NULL,0) || tgen_wait_batch_timeout(h,&r,5000) ||
           r.p1.status!=TGEN_STATUS_SUCCESS || r.p1.resp_counter!=N) return -1;
    }
    *complete=host_tsc_begin();
    return 0;
}
static int verify(const arm_t *a, plat_buf_t *b, tgen_handle_t *h, uint64_t before) {
    if(a->dev) {
        uint64_t witness=0,after=0;
        if(tgen_pw_readback(h,1,&witness,&after) || witness!=a->mask ||
           ((after-before)&TGEN_PW_PBEATS_MASK)!=(a->mask==UINT64_MAX?0:N)) {
            fprintf(stderr,"mask/witness/PBEATS gate failed: %s %s\n",a->name,a->start);
            return -1;
        }
    }
    int bad=0;
    for(int i=0;i<N;i++) {
        volatile uint8_t *p=(volatile uint8_t *)line(b,i);
        for(int j=0;j<64;j++) {
            uint8_t want=(a->dev && ((a->mask>>j)&1))?0xa5:(a->held?0x22:0x11);
            bad += p[j]!=want;
        }
    }
    if(bad) fprintf(stderr,"byte gate failed: %s %s bad=%d\n",a->name,a->start,bad);
    return bad?-1:0;
}
static const plat_cha_evt_t ce[] = {
    {"tor_hit", CHA_EV_TOR_INSERTS, 1, TOR_XTRA_IA_HIT_DRD<<32},
    {"tor_miss", CHA_EV_TOR_INSERTS, 1, TOR_XTRA_IA_MISS_DRD<<32},
    {"llc_hit", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_LLC_ANY, LLC_XTRA_DRD_ALL<<32},
    {"sf_hit", CHA_EV_LLC_LOOKUP, UM_LLC_LOOKUP_SF_ANY, LLC_XTRA_DRD_ALL<<32},
};
static const plat_imc_evt_t ie[] = {
    {"cas_rd",PLAT_IMC_EV_CAS,PLAT_IMC_UM_CAS_RD},
    {"cas_wr",PLAT_IMC_EV_CAS,PLAT_IMC_UM_CAS_WR},
};
typedef struct { int64_t v[6]; uint64_t ticks; } window_t;
static int window(plat_cha_t *ch, plat_imc_t *im, plat_buf_t *b, const int *order,
                  int work, uint64_t target, window_t *out) {
    plat_cha_snap_t ca,cb; plat_cha_delta_t cd;
    plat_imc_snap_t ia,ib; plat_imc_delta_t id;
    plat_cha_shutter(ch,1);
    plat_cha_snap(ch,&ca);
    if(plat_imc_snap(im,&ia)) return -1;
    plat_cha_shutter(ch,0);
    uint64_t t=host_tsc_begin(),acc=0;
    if(work) {
        for(int i=0;i<N;i++) acc ^= *line(b,order[i]);
        _mm_lfence();
    } else {
        while(host_tsc_end(t)<target) _mm_pause();
    }
    out->ticks=host_tsc_end(t);
    plat_cha_shutter(ch,1);
    if(plat_imc_snap(im,&ib) || plat_imc_mux_frac(im)<0.999) return -1;
    plat_cha_snap(ch,&cb);
    plat_cha_delta(&ca,&cb,&cd); plat_imc_delta(&ia,&ib,&id);
    for(int i=0;i<4;i++) out->v[i]=plat_cha_sum(&cd,node,i);
    for(int i=0;i<2;i++) out->v[i+4]=plat_imc_sum(&id,i);
    sink ^= acc;
    return 0;
}

int main(int argc,char **argv) {
    plat_pre_cfg_t pre={.need_root=1,.need_msr=1,.need_bar=1,
                        .bdf="0000:bd:00.1",.unfreeze_pmon=1};
    exp_ctx_t *ctx=exp_init(argc,argv,"partial_write_postread_probe",
        "first host read after a completed device write; no pre-probe flush",opts,&pre);
    if(!ctx) return 1;
    if(rounds<1 || rounds>10000 || node!=1 || cpu<0 || seed<=0 || strcmp(bdf,pre.bdf)) {
        fprintf(stderr,"REFUSED: requires node1, positive seed/rounds, default BDF\n");
        exp_finish(ctx); return 2;
    }
    if(ctx->dry_run) {
        plat_report_say(ctx->rep,"dry-run: %d arms x %d rounds x %d lines; latency then fresh PMON WORK/IDLE\n",NA,rounds,N);
        return exp_finish(ctx);
    }
    int rc=1,opened=0; plat_buf_t buf={0}; tgen_handle_t h;
    plat_cha_t *ch=NULL; plat_imc_t *im=NULL;
    if(!ctx->out_dir || numa_node_of_cpu(cpu)!=node) goto out;
    rng=(uint32_t)seed;
    plat_cpu_freq_pin(cpu);
    uint64_t floor=plat_cpu_pin_and_ramp(cpu);
    plat_report_kv_int(ctx->rep,"floor_ns",host_tsc_to_ns(floor));
    if(!floor || host_tsc_to_ns(floor)>26 || plat_cpu_prefetch_off(cpu)<0) goto out;
    plat_report_kv_int(ctx->rep,"prefetch_before",plat_cpu_prefetch_saved_at(0));
    plat_report_kv_int(ctx->rep,"prefetch_during",plat_cpu_prefetch_read(cpu));
    if(plat_buf_alloc(&buf,4096,node,PLAT_PAGE_4K) || buf.nchunks!=1) goto out;
    int hn=-1;
    if(hdm_discover(&hn) || hdm_pa_membership(buf.chunks[0].phys,4096,hn)!=HDM_PA_OUTSIDE) goto out;
    plat_report_kv_int(ctx->rep,"pa",(long long)buf.chunks[0].phys);
    plat_report_kv(ctx->rep,"page","4K");
    if(tgen_open(&h,bdf)) goto out;
    opened=1;
    uint64_t pwid=0,ts=0;
    if(tgen_check_ready(&h) || tgen_pw_probe(&h,&pwid) || tgen_reset(&h) ||
       tgen_set_mode(&h,0) || tgen_pw_disarm(&h)) goto out;
    if(avmm_mem_read64(&h.mem,TIMESTAMP_OFFSET,&ts)) goto out;
    plat_report_kv_int(ctx->rep,"loaded_timestamp",(long long)ts);
    plat_report_kv_int(ctx->rep,"pw_id",(long long)pwid);
    ch=plat_cha_open(2);
    if(!ch) goto out;
    plat_cha_uncore_pin(ch,0x17);
    if(plat_cha_program(ch,ce,4)<=0) goto out;
    im=plat_imc_open(node,ie,2);
    if(!im || plat_imc_unavailable(im) || plat_imc_nbox(im)!=8) goto out;
    plat_report_kv_int(ctx->rep,"imc_boxes",plat_imc_nbox(im));
    plat_report_kv_int(ctx->rep,"cha_boxes",plat_cha_nactive(ch,node));
    FILE *lat=plat_report_raw(ctx->rep,"latency.csv");
    FILE *pm=plat_report_raw(ctx->rep,"pmon.csv");
    if(!lat || !pm) goto out;
    fprintf(lat,"arm,start,round,order,line,first_ns,second_ns\n");
    fprintf(pm,"arm,start,round,work_ticks,idle_ticks,figure,work,idle,net\n");
    plat_report_csv_header(ctx->rep,"arm,start,round,first_p50_ns,second_p50_ns,completion_gap_ns,tor_hit_net,tor_miss_net,llc_hit_net,sf_hit_net,cas_rd_net,cas_wr_net,ops,byte_bad");
    int ai[NA],order[N]; shuffle(ai,NA);
    for(int k=0;k<NA;k++) {
        const arm_t *a=&arms[ai[k]];
        for(int r=0;r<rounds;r++) {
            uint64_t first[N],second[N],complete=0,pb=0;
            shuffle(order,N);
            if(build(a,&buf,&h,&complete,&pb)) goto out;
            uint64_t gap=host_tsc_end(complete);
            for(int i=0;i<N;i++) {
                host_op_result_t v; host_load_cacheable(line(&buf,order[i]),&v);
                first[i]=host_tsc_to_ns(v.latency_ticks); sink ^= v.value_observed;
            }
            for(int i=0;i<N;i++) {
                host_op_result_t v; host_load_cacheable(line(&buf,order[i]),&v);
                second[i]=host_tsc_to_ns(v.latency_ticks); sink ^= v.value_observed;
            }
            if(verify(a,&buf,&h,pb)) goto out;
            for(int i=0;i<N;i++) fprintf(lat,"%s,%s,%d,%d,%d,%" PRIu64 ",%" PRIu64 "\n",
                a->name,a->start,r,i,order[i],first[i],second[i]);
            window_t w={0},idle={0};
            if(build(a,&buf,&h,&complete,&pb) || window(ch,im,&buf,order,1,0,&w) || verify(a,&buf,&h,pb)) goto out;
            if(build(a,&buf,&h,&complete,&pb) || window(ch,im,&buf,order,0,w.ticks,&idle) || verify(a,&buf,&h,pb)) goto out;
            for(int e=0;e<6;e++) fprintf(pm,"%s,%s,%d,%" PRIu64 ",%" PRIu64 ",%s,%" PRId64 ",%" PRId64 ",%" PRId64 "\n",
                a->name,a->start,r,w.ticks,idle.ticks,e<4?ce[e].name:ie[e-4].name,w.v[e],idle.v[e],w.v[e]-idle.v[e]);
            plat_dist_t f,s; plat_dist_u64(first,N,&f);plat_dist_u64(second,N,&s);
            plat_report_csv_row(ctx->rep,"%s,%s,%d,%.1f,%.1f,%" PRIu64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%d,0",
                a->name,a->start,r,f.p50,s.p50,host_tsc_to_ns(gap),
                w.v[0]-idle.v[0],w.v[1]-idle.v[1],w.v[2]-idle.v[2],w.v[3]-idle.v[3],w.v[4]-idle.v[4],w.v[5]-idle.v[5],N);
        }
        plat_report_say(ctx->rep,"completed arm=%s start=%s rounds=%d\n",a->name,a->start,rounds);
        fflush(stdout);
    }
    rc=0;
out:
    if(im) plat_imc_close(im);
    if(ch) plat_cha_close(ch);
    if(opened) {
        if(tgen_pw_disarm(&h) || tgen_check_ready(&h)) rc=1;
        tgen_close(&h);
    }
    plat_buf_free(&buf);
    plat_cpu_prefetch_restore_all();
    plat_report_kv_int(ctx->rep,"prefetch_after",plat_cpu_prefetch_read(cpu));
    plat_report_kv_bool(ctx->rep,"mechanical_pass",rc==0);
    if(exp_finish(ctx)) rc=1;
    return rc;
}
