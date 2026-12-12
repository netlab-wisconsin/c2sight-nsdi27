/*
 * host_arm.c — cacheline_state_latency: the HOST side of one corner.
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * OWNS: test-page allocation and the line visit order, CPU pinning, the seed
 * and the timed measure primitives, the four host-Shared constructions
 * (device / evict / two_core / mature) behind build_host_shared, the op-core
 * clock ramp, and timed_phase -- the TSC-timed pass that writes latencies.csv.
 *
 * The state constructions are the least reproducible part of this experiment.
 * Their comments record WHY each build is shaped the way it is; treat them as
 * part of the measurement, not decoration.
 *
 * DOES NOT OWN: device ops (device_arm.c) -- a device-actor corner calls into
 * that file for both the seed and the measure. Nor any PMON counter: the
 * WORK-IDLE replay in pmon_figs.c re-drives seed_line/measure_line/
 * build_host_shared from here, so a change to any of them silently changes the
 * counter windows too.
 *
 * NOTE (deliberate, not an oversight): the local cmp_u64 and warmup_op_cpu are
 * kept exactly as they were rather than migrated onto plat_stats / plat_cpu.
 * That migration needs hardware to confirm and is tracked separately.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <immintrin.h>
#include <numa.h>
#include <numaif.h>
#include <sys/mman.h>
#include <dirent.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>

#include "platform/plat_ops.h"
#include "platform/plat_timer.h"
#include "freqpin.h"
#include "platform/plat_msr.h"
#include "util.h"
#include "device/traffic_generator.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "device/clst_mon.h"
#include "device/avmm.h"
#include "device/clst_monitor_host.h"   /* clst_global_read_timer + CLST_OFF_GLOBAL_TIMER (host-window stamp) */

#include "coherence/line_state.h"
#include "csl_internal.h"

/* line index in bits 0-5 (0..63), test index in bits 7-13, magic prefix in bits 16-31 -- no overlap */
uint64_t init_pat(int t,int l){ return 0xA5A50000ULL | ((uint64_t)t<<7) | (uint32_t)l; }
uint64_t m_pat   (int t,int l){ return 0x5A5A0000ULL | ((uint64_t)t<<7) | (uint32_t)l; }

int page_alloc2(page_t*pg, const cfg_t*c, dev_ctx_t*dev, int test_idx){
    memset(pg,0,sizeof(*pg));
    if (is_dev(c->home)){
        pg->cbuf = coh_alloc(COH_ORIGIN_HDM, dev->hdm_node, PAGE_SIZE, -1, &dev->h);
        if (!pg->cbuf) return -1;
        pg->base = coh_buf_virt(pg->cbuf);
        pg->phys = (uintptr_t)coh_buf_phys(pg->cbuf);
        pg->node = dev->hdm_node;
    } else {
        pg->base = numa_alloc_onnode(PAGE_SIZE, node_numa(c,c->home));
        if (!pg->base) return -1;
        pg->node = node_numa(c,c->home);
        madvise(pg->base,PAGE_SIZE,MADV_NOHUGEPAGE); mlock(pg->base,PAGE_SIZE);
        pg->phys = virt_to_phys(pg->base);
    }
    for (unsigned l=0;l<LINES_PER_PAGE;l++){
        volatile uint64_t*w=(volatile uint64_t*)((char*)pg->base+l*LINE_SIZE);
        *w=init_pat(test_idx,(int)l); _mm_clflush((const void*)w);
    }
    _mm_mfence();
    return 0;
}

void page_free2(page_t*pg){
    if (pg->cbuf){ coh_free(pg->cbuf); pg->cbuf=NULL; pg->base=NULL; }
    else if (pg->base){ munlock(pg->base,PAGE_SIZE); numa_free(pg->base,PAGE_SIZE); pg->base=NULL; }
}

volatile uint64_t *line_word0(const page_t*pg,int line){ return (volatile uint64_t*)((char*)pg->base+(size_t)line*LINE_SIZE); }

static uint64_t xrand(rng_t *r){ uint64_t x=r->s; x^=x>>12; x^=x<<25; x^=x>>27; r->s=x; return x*0x2545F4914F6CDD1DULL; }

static void permute(int*perm,int n,rng_t*rng){
    for (int i=0;i<n;i++) perm[i]=i;
    for (int i=n-1;i>0;i--){ int j=(int)(xrand(rng)%(uint64_t)(i+1)); int t=perm[i];perm[i]=perm[j];perm[j]=t; }
}

/* Visit order for a page's lines: scan = sequential (0..n-1) to expose the
 * prefetcher; random = Fisher-Yates shuffle to defeat it. */
void fill_order(int *perm, int n, rng_t *rng, int sweep_mode){
    if (sweep_mode==1){ for (int i=0;i<n;i++) perm[i]=i; }
    else permute(perm,n,rng);
}

int pin_cpu(int cpu){
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu,&s);
    if (sched_setaffinity(0,sizeof(s),&s)!=0){ fprintf(stderr,"sched_setaffinity(cpu=%d): %s\n",cpu,strerror(errno)); return -1; }
    return 0;
}

/* Adapter over L2: the seed itself is coherence/line_state's ls_seed_line;
 * this file only supplies the per-line patterns.  The I build's store pattern
 * is init_pat -- the value page_alloc2 already put there -- so --i-construct
 * write changes what the HOME believes without changing what the timed
 * read-back must see. */
void seed_line(const page_t*pg,int line,int test_idx,state_e st){
    ls_seed_line(line_word0(pg,line), st, m_pat(test_idx,line));
}
void seed_line_i(const page_t*pg,int line,int test_idx,state_e st,int i_mode){
    ls_seed_line_mode(line_word0(pg,line), st, m_pat(test_idx,line),
                      i_mode, init_pat(test_idx,line));
}

/* --m-construct fwd: the HOME-socket store that runs before the start-node
 * store, so the start node's RFO is served by a cache-to-cache forward -- the
 * one construction that allocates a HitMe entry on this part
 * (doc/closed_issues/hitme_remote_m_oracle/README.md §3, §3b).  Its pattern
 * differs from m_pat so the timed read-back must still see the START NODE's
 * value: a stale forward of the pre-store copy shows up as "valmismatch". */
uint64_t pre_pat(int t,int l){ return 0x3C3C0000ULL | ((uint64_t)t<<7) | (uint32_t)l; }
int  pre_store_active(const cfg_t*c){ return c->m_construct==1 && c->start_state==ST_M; }
int  pre_store_cpu(const cfg_t*c){ return node_cpu(c,c->home); }
void pre_store_line(const page_t*pg,int line,int t){
    host_op_result_t r; host_store_cacheable(line_word0(pg,line),pre_pat(t,line),&r);
}

/* THE `fwd` PRE-STORE LEG IS L2 NOW: ls_m_pre_store_batch() in
 * src/coherence/line_state.c does the pin + store loop + mfence, so this
 * experiment and osb_upi_bwlat drive one construction rather than two copies
 * that can drift (ds 2026-08-28-osb-upi-bwlat Task 2). These two wrappers
 * only gather the caller's VISIT ORDER into the pointer/pattern arrays the L2
 * entry takes; the ordering, the patterns and the pinned core are unchanged,
 * which is what keeps pmon_figs.c's replay identical to the timed path.
 *
 * PRE_STORE_BATCH_MAX is 64 because both visit orders are bounded by
 * LINES_PER_PAGE (64) and MAX_BUCKET (64). An over-long list is REFUSED, not
 * truncated: a silently short pre-store leaves those lines without the
 * home-socket M copy, so the remote RFO is served from memory and the HitMe
 * entry the construction exists to allocate is simply absent -- a plausible
 * number for a different corner. */
#define PRE_STORE_BATCH_MAX 64

int pre_store_batch(const page_t *const *pgs, const int *lines, const int *ts,
                    int n, int home_cpu){
    if (n<0 || n>PRE_STORE_BATCH_MAX){
        fprintf(stderr,"pre_store_batch: %d lines exceeds %d\n",n,PRE_STORE_BATCH_MAX);
        return -1; }
    volatile uint64_t *w[PRE_STORE_BATCH_MAX];
    uint64_t pre[PRE_STORE_BATCH_MAX];
    for (int i=0;i<n;i++){
        w[i]   = line_word0(pgs[i], lines[i]);
        pre[i] = pre_pat(ts[i], lines[i]);
    }
    return ls_m_pre_store_batch(home_cpu, w, pre, (size_t)n);
}

/* The one-page form: lines[] is the permutation, every line carries test @t. */
int pre_store_page(const page_t*pg,const int*lines,int n,int t,int home_cpu){
    if (n<0 || n>PRE_STORE_BATCH_MAX){
        fprintf(stderr,"pre_store_page: %d lines exceeds %d\n",n,PRE_STORE_BATCH_MAX);
        return -1; }
    const page_t *pgs[PRE_STORE_BATCH_MAX]; int ts[PRE_STORE_BATCH_MAX];
    for (int i=0;i<n;i++){ pgs[i]=pg; ts[i]=t; }
    return pre_store_batch(pgs, lines, ts, n, home_cpu);
}

/* The four host-S constructions and the Sd build moved verbatim to L2:
 * src/coherence/line_state.c (their WHY-comments moved with them). The
 * adapters below only translate this experiment's cfg_t into the explicit
 * ls_cfg_t; the PMON replay in pmon_figs.c re-drives these same entry points,
 * so the counter windows are unchanged by construction. */
static ls_cfg_t ls_cfg_from(dev_ctx_t*d, const cfg_t*c){
    loc_e disp = (c->start_node==LOC_S0) ? LOC_S1 : LOC_S0;   /* disposable co-sharer socket */
    ls_cfg_t k = {
        .keeper_cpu   = node_cpu(c,c->start_node),
        .cosharer_cpu = node_cosharer(c,c->start_node),
        .disp_cpu     = node_cpu(c,disp),
        .disp_node    = node_numa(c,disp),
        .thrash_mb    = c->thrash_mb,
        .tgen         = d ? &d->h : NULL,
        .target_hdm   = target_hdm_for(c),
    };
    return k;
}

/* Sd: keeper S + device S (the device keeps its copy). */
void host_share_with_dev(dev_ctx_t*d,const cfg_t*c,const page_t*pg,int n){
    ls_cfg_t k = ls_cfg_from(d,c);
    ls_share_with_dev(&k, pg->phys, n);
}

/* host-S dispatcher; mode values == the historical --s-construct encoding. */
void build_host_shared(dev_ctx_t*d,const cfg_t*c,const page_t*pg,int n){
    ls_cfg_t k = ls_cfg_from(d,c);
    ls_build_shared(c->s_construct, &k, pg->base, pg->phys, n);
}

/* Predict the value a host read should observe. A device-seeded M line was
 * written by the traffic generator with the constant DEV_SEED_PAT (see
 * dev_seed_line), not the per-line m_pat a host store would use; account for
 * that or every device-Modified line reads back as a (false) value mismatch. */
static uint64_t expected_val(int t,int l,state_e st,int dev_seed){
    if (st==ST_M) return dev_seed ? DEV_SEED_PAT : m_pat(t,l);
    return init_pat(t,l);
}

uint64_t measure_line(const page_t*pg,int line,int t,op_e op,uint64_t*val_out){
    volatile uint64_t*w=line_word0(pg,line); host_op_result_t r;
    if (op==OP_R){ host_load_cacheable(w,&r); *val_out=r.value_observed; }
    else         { host_store_cacheable(w,m_pat(t,line)^0xF,&r); *val_out=0; }
    return r.latency_ticks;
}

/* Ramp the op CPU back to full clock before the timed loop. Constructions
 * that drive the traffic generator (honest-S, CXL start node, HDM home) used
 * to sleep ~1 ms per tgen task; schedutil then parks the core at 0.8 GHz and
 * the rdtscp+mfence bracket — a fixed ~89 CORE cycles — reads 113 ns instead
 * of 44 ns. A plain rdtscp spin does NOT ramp the core back up; a sustained
 * loop of real measured loads (the very pattern we are about to time) does,
 * in ~500 us. Touches one scratch line, so it cannot disturb the test page. */
static void warmup_op_cpu(void){
    static volatile uint64_t scratch[8] __attribute__((aligned(64)));
    host_op_result_t r; uint64_t t0=host_tsc_begin();
    do { for (int i=0;i<32;i++) host_load_cacheable(scratch,&r); }
    while (host_tsc_to_ns(host_tsc_end(t0)) < 1000000ull);   /* ~1 ms */
}

typedef struct { int test_idx,line_idx; uintptr_t pa; int cpu; uint64_t ticks,ns,value; int ok; int fpga; uint64_t hot_ticks; } sample_t;

/* One timed test (one page). out!=NULL records samples. */
static int run_one_test(const cfg_t*c,dev_ctx_t*dev,int test_idx,rng_t*rng,sample_t*out,int*out_n){
    page_t pg; if (page_alloc2(&pg,c,dev,test_idx)!=0){ fprintf(stderr,"page_alloc failed t%d\n",test_idx); return -1; }
    int perm[LINES_PER_PAGE]; int n=c->iters<(int)LINES_PER_PAGE?c->iters:(int)LINES_PER_PAGE;
    fill_order(perm,n,rng,c->sweep_mode);
    int bat = dev_batched(c);   /* scan-order consecutive lines -> one batched task */
    /* ---- seed phase (actor = start_node) ---- */
    if (is_dev(c->start_node)){
        if (bat) dev_seed_page(dev,c,pg.phys,(uint32_t)n);
        else for (int k=0;k<n;k++) dev_seed_line(dev,c,pg.phys+(uintptr_t)perm[k]*LINE_SIZE);
    } else {
        if (pre_store_active(c)){                    /* --m-construct fwd: home-socket M first */
            if (pre_store_page(&pg,perm,n,test_idx,pre_store_cpu(c))!=0){ page_free2(&pg); return -1; }
        }
        if (pin_cpu(node_cpu(c,c->start_node))!=0){ page_free2(&pg); return -1; }
        for (int k=0;k<n;k++) seed_line_i(&pg,perm[k],test_idx,c->start_state,c->i_construct);
        _mm_mfence();
        if (c->start_state==ST_S)       build_host_shared(dev,c,&pg,n);  /* E -> sole-sharer S */
        else if (c->start_state==ST_SD) host_share_with_dev(dev,c,&pg,n);/* E -> S + device S  */
    }
    /* ---- measure phase (actor = op_node) ---- */
    int dev_op = is_dev(c->op_node);
    int opcpu  = op_cpu_of(c);
    if (!dev_op && pin_cpu(opcpu)!=0){ page_free2(&pg); return -1; }
    /* A DEVICE op is issued by this thread's MMIO. Left alone the thread stays
     * where the seed phase pinned it -- on the HOLDER -- so the holder core
     * would poll the BAR while its own caches answer the device's snoop.
     * --op-cpu moves it to a core of its own (ds 2026-09-11 §3: neither the
     * holder nor its SMT sibling). */
    if (dev_op && c->op_cpu>=0 && pin_cpu(c->op_cpu)!=0){ page_free2(&pg); return -1; }
    if (!dev_op) warmup_op_cpu();   /* restore core clock after construction */
    if (bat){
        /* One serialized batched task times all n lines; per-op latency is
         * total/n. Every line in this page is recorded with that per-op value
         * (the batch only yields a per-page mean, not a per-line distribution). */
        uint64_t ns=0; uint64_t ticks=dev_measure_page(dev,c,pg.phys,(uint32_t)n,&ns);
        if (out) for (int k=0;k<n;k++){ sample_t*s=&out[*out_n];
            s->test_idx=test_idx; s->line_idx=k; s->pa=pg.phys+(uintptr_t)k*LINE_SIZE;
            s->cpu=-1; s->ticks=ticks; s->ns=ns; s->value=0; s->ok=1; s->fpga=1;
            (*out_n)++; }
    } else {
        for (int k=0;k<n;k++){
            int line=perm[k]; uint64_t val=0,ns=0,ticks,hot=0; int okv,fpga;
            if (dev_op){ ticks=dev_measure_line(dev,c,pg.phys+(uintptr_t)line*LINE_SIZE,test_idx,line,&ns);
                         okv=1; fpga=1; val=0; }
            else       { ticks=measure_line(&pg,line,test_idx,c->op,&val); ns=host_tsc_to_ns(ticks); fpga=0;
                         okv=(c->op==OP_W)?1:(val==expected_val(test_idx,line,c->start_state,is_dev(c->start_node)));
                         /* Immediate re-measure of the SAME line: it is now
                          * guaranteed hot in L1, so this reads the in-situ
                          * bracket floor at the actual core clock. Per sample:
                          * latency_ns ≈ hot_ns  ⇒ the seeded line was still
                          * cached when measured;  latency_ns ≫ hot_ns ⇒ it
                          * had been silently evicted (construction artifact). */
                         uint64_t v2=0; hot=measure_line(&pg,line,test_idx,c->op,&v2); }
            if (out){ sample_t*s=&out[*out_n];
                s->test_idx=test_idx; s->line_idx=line; s->pa=pg.phys+(uintptr_t)line*LINE_SIZE;
                s->cpu=opcpu; s->ticks=ticks; s->ns=ns; s->value=val; s->ok=okv; s->fpga=fpga;
                s->hot_ticks=hot;
                (*out_n)++; }
        }
    }
    page_free2(&pg);
    return 0;
}

int cmp_u64(const void*a,const void*b){
    uint64_t x=*(const uint64_t*)a, y=*(const uint64_t*)b;
    return (x>y)-(x<y);
}

int timed_phase(const cfg_t*c,dev_ctx_t*dev,const char*nm,FILE*csv,FILE*rpt,double*med_out,long*nsamp_out){
    rng_t rng={ c->seed?c->seed:((uint64_t)time(NULL)^(uint64_t)getpid()) };
    int per=c->iters<(int)LINES_PER_PAGE?c->iters:(int)LINES_PER_PAGE;
    int subtests=c->tests*pages_needed(c);
    long cap=(long)subtests*per; sample_t*buf=calloc((size_t)cap,sizeof(sample_t));
    if (!buf){ fprintf(stderr,"oom\n"); return -1; }
    int n=0;
    for (int t=0;t<subtests;t++){ cfg_t cc=*c; cc.iters=per; if (run_one_test(&cc,dev,t,&rng,buf,&n)!=0){ free(buf); return -1; } }
    fprintf(csv,"case,home,start_node,start_state,op_node,op,test_idx,line_idx,pa,cpu,"
                "timing_source,latency_ticks,latency_ns,value_observed,status,hot_ns\n");
    for (int i=0;i<n;i++){ sample_t*s=&buf[i];
        const char*status = s->fpga ? (c->op==OP_R?"dev":"ok") : (s->ok?"ok":"valmismatch");
        fprintf(csv,"%s,%s,%s,%s,%s,%s,%d,%d,0x%lx,%d,%s,%lu,%lu,0x%lx,%s,%lu\n",
            nm,home_str(c->home),node_str(c->start_node),state_str(c->start_state),
            node_str(c->op_node),op_str(c->op),s->test_idx,s->line_idx,(unsigned long)s->pa,s->cpu,
            s->fpga?"fpga":"tsc",(unsigned long)s->ticks,(unsigned long)s->ns,(unsigned long)s->value,status,
            (unsigned long)host_tsc_to_ns(s->hot_ticks));
    }
    double med=0;
    if (n>0){ uint64_t*v=malloc((size_t)n*sizeof(uint64_t));
        if (!v){ free(buf); return -1; }
        for(int i=0;i<n;i++) v[i]=buf[i].ns;
        qsort(v,(size_t)n,sizeof(uint64_t),cmp_u64);
        med=(n&1)?(double)v[n/2]:0.5*((double)v[n/2-1]+(double)v[n/2]);
        fprintf(rpt,"timed: samples=%d median_ns=%.1f min_ns=%lu max_ns=%lu\n",n,med,(unsigned long)v[0],(unsigned long)v[n-1]);
        /* In-situ instrumentation floor: the immediate hot re-measure of each
         * timed line (host cells only). median latency ≈ median hot floor
         * means the measured op was a cache hit; a large gap means the op
         * genuinely went off-core. */
        int nh=0; for(int i=0;i<n;i++) if (!buf[i].fpga && buf[i].hot_ticks) nh++;
        if (nh>0){
            uint64_t*hv=malloc((size_t)nh*sizeof(uint64_t)); int j=0;
            if (hv){
                for(int i=0;i<n;i++) if (!buf[i].fpga && buf[i].hot_ticks)
                    hv[j++]=host_tsc_to_ns(buf[i].hot_ticks);
                qsort(hv,(size_t)nh,sizeof(uint64_t),cmp_u64);
                fprintf(rpt,"timed_hot_floor: samples=%d median_ns=%lu min_ns=%lu max_ns=%lu "
                            "(immediate re-measure of each line; bracket floor + hit)\n",
                        nh,(unsigned long)hv[nh/2],(unsigned long)hv[0],(unsigned long)hv[nh-1]);
                free(hv);
            }
        }
        free(v);
    }
    *med_out=med; *nsamp_out=n; free(buf); return 0;
}
