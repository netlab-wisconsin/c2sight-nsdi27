/* Path2 no-holder partial-write/read classifier.
 * Design authority: doc/specs/2026-09-12-path2-partial-write-read-ds.zh.md. */
#include <immintrin.h>
#include <inttypes.h>
#include <numa.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exp.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_timer.h"

#define LINE 64u
#define POOL 4096u
#define NLINES (POOL / LINE)
#define OLD UINT64_C(0x1111111111111111)
#define NEW UINT64_C(0xa5a5a5a5a5a5a5a5)

typedef struct {
    const char *arm, *phase, *pass, *bdf;
    int cpu, node, samples, pairs, ops, drain_us;
} cfg_t;
typedef struct { const char *name; int dev, bytes; uint8_t hint; uint64_t mask; } arm_t;

static const arm_t arms[] = {
    {"NTWF",0,64,0,0}, {"NTW",0,32,0,0},
    {"NCP",1,32,TGEN_HINT_WR_NC_PUSH,UINT64_C(0x00000000ffffffff)},
    {"NCPF",1,64,TGEN_HINT_WR_NC_PUSH,UINT64_MAX},
    {"NC",1,32,TGEN_HINT_WR_NC,UINT64_C(0x00000000ffffffff)},
    {"NCF",1,64,TGEN_HINT_WR_NC,UINT64_MAX},
};
static const plat_imc_evt_t imc_overview[] = {
    {"cas_rd",PLAT_IMC_EV_CAS,PLAT_IMC_UM_CAS_RD},
    {"regular",PLAT_IMC_EV_CAS,0xc3u},
    {"underfill",PLAT_IMC_EV_CAS,0xccu},
    {"cas_wr",PLAT_IMC_EV_CAS,PLAT_IMC_UM_CAS_WR},
};
static const plat_imc_evt_t imc_detail[] = {
    {"regular",PLAT_IMC_EV_CAS,0xc1u},
    {"auto_pre_regular",PLAT_IMC_EV_CAS,0xc2u},
    {"underfill",PLAT_IMC_EV_CAS,0xc4u},
    {"auto_pre_underfill",PLAT_IMC_EV_CAS,0xc8u},
};
static const plat_imc_evt_t m2m[] = {
    {"imc_reads",PLAT_M2M_EV_IMC_READS,PLAT_M2M_UM_IMC_READS_ALL},
    {"imc_writes",PLAT_M2M_EV_IMC_WRITES,PLAT_M2M_UM_IMC_WRITES_ALL},
    {"directory_lookup",PLAT_M2M_EV_DIR_LOOKUP,PLAT_M2M_UM_DIR_LOOKUP_ANY},
    {"directory_update",PLAT_M2M_EV_DIR_UPDATE,PLAT_M2M_UM_DIR_UPDATE_ANY},
};
static const plat_cha_evt_t cha_tor[] = {
    {"tor_ia",CHA_EV_TOR_INSERTS,TOR_UMASK_IA,(uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT},
    {"tor_prq",CHA_EV_TOR_INSERTS,TOR_UMASK_PRQ_NON_IOSF,(uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT},
    {"osb",CHA_EV_OSB,0x1f,0}, {"dir_lookup",CHA_EV_DIR_LOOKUP,0x03,0},
};
static const plat_cha_evt_t cha_lookup[] = {
    {"sf_lookup",CHA_EV_LLC_LOOKUP,UM_LLC_LOOKUP_SF_ANY,(uint64_t)LLC_XTRA_ANY_ALL << LLC_XTRA_SHIFT},
    {"llc_lookup",CHA_EV_LLC_LOOKUP,UM_LLC_LOOKUP_LLC_ANY,(uint64_t)LLC_XTRA_ANY_ALL << LLC_XTRA_SHIFT},
    {"requests_reads_local",CHA_EV_REQUESTS,REQUESTS_PMON_UMASK_READS_LOCAL,0},
    {"dir_update",CHA_EV_DIR_UPDATE,0x03,0},
};

static const arm_t *find_arm(const char *s)
{
    for (size_t i = 0; i < sizeof(arms)/sizeof(arms[0]); i++)
        if (!strcmp(s, arms[i].name)) return &arms[i];
    return NULL;
}
static volatile uint8_t *line(plat_buf_t *b, unsigned i)
{ return (volatile uint8_t *)b->base + (i % NLINES) * LINE; }
static void setup(plat_buf_t *b, unsigned i)
{
    volatile uint64_t *p = (volatile uint64_t *)line(b, i);
    for (int w = 0; w < 8; w++) p[w] = OLD;
    _mm_mfence(); _mm_clflush((const void *)p); _mm_mfence();
}
#pragma GCC push_options
#pragma GCC target("avx2")
static uint64_t host_write(const arm_t *a, volatile uint8_t *p)
{
    __m256i v = _mm256_set1_epi64x((long long)NEW);
    uint64_t t = host_tsc_begin();
    _mm256_stream_si256((__m256i *)(void *)p, v);
    if (a->bytes == 64) _mm256_stream_si256((__m256i *)(void *)(p + 32), v);
    _mm_mfence();
    return host_tsc_end(t);
}
#pragma GCC pop_options
static uint64_t frame(void)
{
    uint64_t t = host_tsc_begin(); _mm_mfence(); return host_tsc_end(t);
}
static int dev_write(tgen_handle_t *h, const arm_t *a, uint64_t pa,
                     uint64_t *cycles)
{
    tgen_config_t c = {0}; tgen_status_t st = TGEN_STATUS_INVALID;
    uint32_t cyc = 0, issued = 0, completed = 0, outstanding = 0;
    uint64_t before = 0, after = 0, witness = 0;
    c.address=pa; c.pattern=NEW; c.times=1; c.stride=LINE; c.is_write=1;
    c.cache_hint=a->hint; c.wstrb=a->mask; c.target_hdm=0;
    if (tgen_pw_readback(h,1,NULL,&before) ||
        tgen_run_timed(h,&c,&st,&cyc) || st != TGEN_STATUS_SUCCESS ||
        tgen_task_counts(h,&issued,&completed) || issued != 1 || completed != 1)
        return -1;
    if (tgen_pw_readback(h,1,&witness,&after) || witness != a->mask ||
        ((after-before) & TGEN_PW_PBEATS_MASK) != (a->mask == UINT64_MAX ? 0u : 1u) ||
        tgen_window_status(h,&outstanding,NULL,NULL,NULL) || outstanding)
        return -1;
    *cycles=cyc; return 0;
}
static int issue(const arm_t *a, plat_buf_t *b, tgen_handle_t *h, unsigned i,
                 uint64_t *ticks)
{
    return a->dev ? dev_write(h,a,b->chunks[0].phys+(i%NLINES)*LINE,ticks)
                  : ((*ticks=host_write(a,line(b,i))),0);
}
static int bytes_ok(const arm_t *a, volatile uint8_t *p)
{
    int bad=0;
    for (int i=0;i<64;i++) if (p[i] != (i<a->bytes ? 0xa5 : 0x11)) bad++;
    return bad;
}
static void wait_ticks(uint64_t ticks)
{
    uint64_t t=host_tsc_begin(); while (host_tsc_end(t)<ticks) _mm_pause();
}
static int cmp_double(const void *x,const void *y)
{ double a=*(const double *)x,b=*(const double *)y; return (a>b)-(a<b); }

static int replay_imc(const cfg_t *c, const arm_t *a, plat_buf_t *b,
                      tgen_handle_t *h, const plat_imc_evt_t *events,
                      int nevent, int is_m2m, FILE *out)
{
    plat_imc_t *p = is_m2m ? plat_m2m_open(c->node,events,nevent) :
                              plat_imc_open(c->node,events,nevent);
    if (!p || plat_imc_unavailable(p)) { if(p)plat_imc_close(p); return -1; }
    for (int pair=0;pair<c->pairs;pair++) {
        plat_imc_snap_t wa,wb,ia,ib; plat_imc_delta_t wd,id;
        uint64_t t0, work_ticks, idle_ticks;
        for(int i=0;i<c->ops;i++)setup(b,pair*c->ops+i);
        if(plat_imc_snap(p,&wa)) goto fail;
        t0=host_tsc_begin();
        for(int i=0;i<c->ops;i++){uint64_t t;if(issue(a,b,h,pair*c->ops+i,&t))goto fail;}
        work_ticks=host_tsc_end(t0);
        if(c->drain_us) { for(volatile int i=0;i<c->drain_us*100;i++)_mm_pause(); }
        if(plat_imc_snap(p,&wb)||plat_imc_mux_frac(p)<.999999)goto fail;
        for(int i=0;i<c->ops;i++)setup(b,pair*c->ops+i);
        if(plat_imc_snap(p,&ia))goto fail;
        t0=host_tsc_begin();wait_ticks(work_ticks);idle_ticks=host_tsc_end(t0);
        if(c->drain_us) { for(volatile int i=0;i<c->drain_us*100;i++)_mm_pause(); }
        if(plat_imc_snap(p,&ib)||plat_imc_mux_frac(p)<.999999)goto fail;
        plat_imc_delta(&wa,&wb,&wd);plat_imc_delta(&ia,&ib,&id);
        for(int e=0;e<nevent;e++){int64_t w=plat_imc_sum(&wd,e),d=plat_imc_sum(&id,e);
            fprintf(out,"%s,%s,%d,sum,%d,%s,0x%02x,0x%x,0x0,0x0,%" PRId64 ",%" PRId64 ",%" PRIu64 ",%" PRIu64 ",%" PRId64 ",%d,1.000000,1\n",
                a->name,c->pass,pair,c->node,events[e].name,events[e].event,events[e].umask,
                w,d,host_tsc_to_ns(work_ticks),host_tsc_to_ns(idle_ticks),w-d,c->ops);}
    }
    plat_imc_close(p);return 0;
fail: plat_imc_close(p);return -1;
}
static int replay_cha(const cfg_t *c,const arm_t *a,plat_buf_t *b,tgen_handle_t *h,
                      const plat_cha_evt_t *events,int nevent,FILE *out)
{
    plat_cha_t *p=plat_cha_open(2); if(!p||plat_cha_program(p,events,nevent)<=0){if(p)plat_cha_close(p);return -1;}
    plat_cha_uncore_pin(p,0x17);
    for(int pair=0;pair<c->pairs;pair++){
        plat_cha_snap_t wa,wb,ia,ib;plat_cha_delta_t wd,id;uint64_t t0,wt,it;
        for(int i=0;i<c->ops;i++)setup(b,pair*c->ops+i);
        plat_cha_shutter(p,1);plat_cha_snap(p,&wa);plat_cha_shutter(p,0);t0=host_tsc_begin();
        for(int i=0;i<c->ops;i++){uint64_t t;if(issue(a,b,h,pair*c->ops+i,&t))goto fail;}
        wt=host_tsc_end(t0);plat_cha_shutter(p,1);plat_cha_snap(p,&wb);
        for(int i=0;i<c->ops;i++)setup(b,pair*c->ops+i);
        plat_cha_snap(p,&ia);plat_cha_shutter(p,0);t0=host_tsc_begin();wait_ticks(wt);it=host_tsc_end(t0);plat_cha_shutter(p,1);plat_cha_snap(p,&ib);
        plat_cha_delta(&wa,&wb,&wd);plat_cha_delta(&ia,&ib,&id);
        for(int e=0;e<nevent;e++){int64_t w=plat_cha_sum(&wd,c->node,e),d=plat_cha_sum(&id,c->node,e);
            fprintf(out,"%s,%s,%d,sum,%d,%s,0x%02x,0x%02x,0x%" PRIx64 ",0x0,%" PRId64 ",%" PRId64 ",%" PRIu64 ",%" PRIu64 ",%" PRId64 ",%d,1.000000,1\n",
                a->name,c->pass,pair,c->node,events[e].name,events[e].event,events[e].umask,
                events[e].umask_ext,w,d,host_tsc_to_ns(wt),host_tsc_to_ns(it),w-d,c->ops);}
    }
    plat_cha_close(p);return 0;
fail:plat_cha_close(p);return -1;
}

int main(int argc,char **argv)
{
    cfg_t c={.arm="NTW",.phase="latency",.pass="imc_overview",.bdf="0000:bd:00.1",
             .cpu=36,.node=1,.samples=1024,.pairs=30,.ops=64,.drain_us=50};
    const plat_opt_t opts[]={
        {"arm",PLAT_OPT_STR,&c.arm,"NTWF|NTW|NCP|NCPF|NC|NCF"},
        {"phase",PLAT_OPT_STR,&c.phase,"latency|pmon"},
        {"pass",PLAT_OPT_STR,&c.pass,"imc_overview|imc_detail|m2m|cha_tor|cha_lookup"},
        {"cpu",PLAT_OPT_INT,&c.cpu,"host setup/NT issuer CPU"},{"node",PLAT_OPT_INT,&c.node,"host DRAM NUMA node"},
        {"samples",PLAT_OPT_INT,&c.samples,"independent latency samples"},{"pairs",PLAT_OPT_INT,&c.pairs,"matched PMON pairs"},
        {"ops",PLAT_OPT_INT,&c.ops,"distinct writes per PMON work window"},{"drain-us",PLAT_OPT_INT,&c.drain_us,"post-demand drain"},
        {"bdf",PLAT_OPT_STR,&c.bdf,"device BDF"},{0}};
    const plat_pre_cfg_t pre={.need_root=1,.need_msr=1,.need_bar=1,.bdf="0000:bd:00.1",.unfreeze_pmon=1};
    exp_ctx_t *ctx=exp_init(argc,argv,"path2_partial_write_read_probe","Path2 partial-write read classification",opts,&pre);
    const arm_t *a=find_arm(c.arm);
    if(!ctx)return 1;
    if(!a||(strcmp(c.phase,"latency")&&strcmp(c.phase,"pmon"))||c.node!=1||c.cpu<0||c.samples<1||c.pairs<1||c.ops<1||c.ops>(int)NLINES||c.drain_us<0||strcmp(c.bdf,pre.bdf)){
        fprintf(stderr,"REFUSED: invalid arm/phase/counts or non-Path2 topology\n");exp_finish(ctx);return 2;}
    plat_report_kv(ctx->rep,"arm","%s",a->name);plat_report_kv_int(ctx->rep,"payload_bytes",a->bytes);
    if(ctx->dry_run){plat_report_say(ctx->rep,"dry-run arm=%s phase=%s pass=%s samples=%d pairs=%d ops=%d\n",a->name,c.phase,c.pass,c.samples,c.pairs,c.ops);return exp_finish(ctx);}
    int rc=1,opened=0;plat_buf_t b={0};tgen_handle_t h;
    if(!ctx->out_dir||numa_node_of_cpu(c.cpu)!=c.node||plat_cpu_pin_and_ramp(c.cpu)==0)goto out;
    if(plat_buf_alloc(&b,POOL,c.node,PLAT_PAGE_4K)||b.nchunks!=1)goto out;
    int hn=-1;if(hdm_discover(&hn)||hdm_pa_membership(b.chunks[0].phys,POOL,hn)!=HDM_PA_OUTSIDE)goto out;
    if (tgen_open(&h,c.bdf)) goto out;
    opened=1;
    if(tgen_check_ready(&h)||tgen_reset(&h)||tgen_set_mode(&h,TGEN_MODE_SERIALIZE)||tgen_window_set(&h,1))goto out;
    uint64_t pwid=0;if((a->dev&&tgen_pw_probe(&h,&pwid))||(!a->dev&&tgen_pw_supported(&h)&&tgen_pw_disarm(&h)))goto out;
    plat_report_kv_int(ctx->rep,"pw_id",(long long)pwid);plat_report_kv_int(ctx->rep,"max_inflight",1);
    if(!strcmp(c.phase,"latency")){
        FILE *raw=plat_report_raw(ctx->rep,"latency.csv");double *v=calloc((size_t)c.samples,sizeof(*v)),*z=calloc((size_t)c.samples,sizeof(*z));if(!raw||!v||!z){free(v);free(z);goto out;}
        fprintf(raw,"arm,payload_bytes,sample,clock_domain,raw_ticks,raw_ns,frame_ns,corrected_ns,completed_ops,byte_bad\n");
        for(int i=0;i<c.samples;i++){uint64_t t;setup(&b,(unsigned)i);if(issue(a,&b,&h,i,&t)||bytes_ok(a,line(&b,i))){free(v);free(z);goto out;}v[i]=a->dev?tgen_cycles_to_ns((uint32_t)t):host_tsc_to_ns(t);double f=a->dev?0:host_tsc_to_ns(frame());z[i]=v[i]-f;fprintf(raw,"%s,%d,%d,%s,%" PRIu64 ",%.3f,%.3f,%.3f,1,0\n",a->name,a->bytes,i,a->dev?"fpga":"tsc",t,v[i],f,z[i]);}
        qsort(v,c.samples,sizeof(*v),cmp_double);qsort(z,c.samples,sizeof(*z),cmp_double);double sum=0;for(int i=0;i<c.samples;i++)sum+=v[i];
        plat_report_csv_header(ctx->rep,"arm,payload_bytes,phase,pass,completed_ops,lat_raw_p50_ns,lat_corrected_p50_ns,lat_p95_ns,lat_mean_ns,gates");
        plat_report_csv_row(ctx->rep,"%s,%d,latency,NA,%d,%.3f,%.3f,%.3f,%.3f,PASS",a->name,a->bytes,c.samples,v[c.samples/2],z[c.samples/2],v[(95*(c.samples-1))/100],sum/c.samples);free(v);free(z);rc=0;
    }else{
        FILE *raw=plat_report_raw(ctx->rep,"pmon.csv");if(!raw)goto out;
        fprintf(raw,"arm,pass,pair,region,socket,figure,event,umask,ext,filter,work,idle,work_ns,idle_ns,net_signed,ops,mux_frac,available\n");
        if(!strcmp(c.pass,"imc_overview"))rc=replay_imc(&c,a,&b,&h,imc_overview,4,0,raw);
        else if(!strcmp(c.pass,"imc_detail"))rc=replay_imc(&c,a,&b,&h,imc_detail,4,0,raw);
        else if(!strcmp(c.pass,"m2m"))rc=replay_imc(&c,a,&b,&h,m2m,4,1,raw);
        else if(!strcmp(c.pass,"cha_tor"))rc=replay_cha(&c,a,&b,&h,cha_tor,4,raw);
        else if(!strcmp(c.pass,"cha_lookup"))rc=replay_cha(&c,a,&b,&h,cha_lookup,4,raw);
        else {fprintf(stderr,"REFUSED: %s requires uncalibrated WPQ-hit encodings\n",c.pass);rc=-1;}
        if(!rc){plat_report_csv_header(ctx->rep,"arm,payload_bytes,phase,pass,completed_ops,lat_raw_p50_ns,lat_corrected_p50_ns,lat_p95_ns,lat_mean_ns,gates");plat_report_csv_row(ctx->rep,"%s,%d,pmon,%s,%d,,,,,PASS",a->name,a->bytes,c.pass,c.pairs*c.ops);}
    }
out:
    if(opened){if(tgen_pw_disarm(&h)||tgen_window_set(&h,0)||tgen_set_mode(&h,0)||tgen_check_ready(&h))rc=1;tgen_close(&h);}
    plat_buf_free(&b);plat_cpu_prefetch_restore_all();if(exp_finish(ctx))rc=1;return rc;
}
