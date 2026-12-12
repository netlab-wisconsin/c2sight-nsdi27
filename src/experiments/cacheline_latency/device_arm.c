/*
 * device_arm.c — cacheline_state_latency: the DEVICE side of one corner.
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * OWNS: the dev_ctx_t lifecycle (dev_open / dev_close, HDM node discovery),
 * the target_hdm invariant, the four traffic-generator primitives (per-op and
 * batched seed + measure), the batching predicate, and clst_phase -- the
 * PA-filtered CLST H2D-snoop capture with its positive control, its phase
 * stamps and the unified event-trace dump.
 *
 * THE WEDGE INVARIANT lives here: target_hdm_for() is the single place that
 * decides a{r,w}user[5]. Misdriving it for an HDM PA wedges the DCOH MSHR and
 * only a power cycle recovers. Every tgen call in this file routes through it.
 *
 * DOES NOT OWN: host ops or host state construction (host_arm.c), which
 * clst_phase calls into for the seed and the measured host op. Device op
 * timing comes from the traffic generator's own FPGA cycle count -- it is a
 * different clock from the host TSC and the two are never mixed.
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

#include "csl_internal.h"

/* THE wedge-avoidance invariant, in one place: HDM home -> target_hdm=1. */
int target_hdm_for(const cfg_t*c){ return is_dev(c->home) ? 1 : 0; }
int cell_uses_device(const cfg_t*c){
    /* host-S via --s-construct evict is device-free; everything else that names
     * the device, or a device-assisted host-S/Sd build, opens the FPGA. */
    int s_needs_dev = (c->start_state==ST_S && c->s_construct==0)   /* device build */
                    || (c->start_state==ST_SD);                     /* Sd always keeps device */
    return is_dev(c->home)||is_dev(c->start_node)||is_dev(c->op_node)
        || (s_needs_dev && !is_dev(c->start_node));
}

#define DEV_MEAS_PAT 0xCCCCCCCCCCCCCCCCULL

/* ── --dev-start-hint ────────────────────────────────────────────────────────
 * The corner string names the state the device ENDS in; it cannot name the op
 * that put it there. For S / E / M that is not a loss -- one device op reaches
 * each. For I it is: RdCurr, WOWrInvF and ItoMWr all leave the DCOH with no
 * copy, and a DCOH flush leaves it with no copy too, but the four leave very
 * different things at the HOME (an SF entry or not, a line pushed into the LS
 * LLC or not). `S1.CXL_I.S0_R` is therefore four experiments, and this flag is
 * what separates them (ds 2026-09-08-tl-smoke block C, cells C1 / C5 / C6).
 *
 * AUTO reproduces the historical state-driven seed exactly, so every corner
 * measured before 2026-09-08 is byte-for-byte unmoved. */
const char *dev_start_hint_str(int h){
    switch(h){
        case DSH_NC:         return "nc";
        case DSH_SHARED:     return "shared";
        case DSH_OWNED:      return "owned";
        case DSH_WR_NC:      return "wr-nc";
        case DSH_WR_OWNED:   return "wr-owned";
        case DSH_WR_NC_PUSH: return "wr-nc_push";
        default:             return "auto";
    }
}
/* Which start_state each hint is ALLOWED to claim. RdCurr, WOWrInvF and ItoMWr
 * all end with the device holding nothing, so all three claim I. */
state_e dev_start_hint_state(int h){
    switch(h){
        case DSH_SHARED:   return ST_S;
        case DSH_OWNED:    return ST_E;
        case DSH_WR_OWNED: return ST_M;
        default:           return ST_I;   /* nc, wr-nc, wr-nc_push */
    }
}

/* ds G10: the construction op is TIMED and its rc is checked, because "the
 * device did nothing" and "the device did the wrong thing" both look like a
 * clean host read afterwards. */
static uint32_t g_seed_n;
static double   g_seed_ns_sum;
static int      g_seed_err;
void dev_seed_stats(uint32_t *n, double *mean_ns, int *n_err){
    if (n)       *n = g_seed_n;
    if (mean_ns) *mean_ns = g_seed_n ? g_seed_ns_sum/(double)g_seed_n : 0.0;
    if (n_err)   *n_err = g_seed_err;
}

/* One hint-driven seed op on one line. Timed, so G10 has something to check. */
static void dev_seed_line_hint(dev_ctx_t*d,int hint,uint64_t pa,int th){
    tgen_status_t st; uint32_t cyc=0; int rc;
    switch(hint){
        case DSH_NC:         rc=tgen_run_read_timed (&d->h,pa,TGEN_HINT_RD_NC    ,th,&st,&cyc); break;
        case DSH_SHARED:     rc=tgen_run_read_timed (&d->h,pa,TGEN_HINT_RD_SHARED,th,&st,&cyc); break;
        case DSH_OWNED:      rc=tgen_run_read_timed (&d->h,pa,TGEN_HINT_RD_OWNED ,th,&st,&cyc); break;
        case DSH_WR_NC:      rc=tgen_run_write_fence_timed(&d->h,pa,DEV_SEED_PAT,TGEN_HINT_WR_NC     ,th,&st,&cyc); break;
        case DSH_WR_OWNED:   rc=tgen_run_write_fence_timed(&d->h,pa,DEV_SEED_PAT,TGEN_HINT_WR_OWNED  ,th,&st,&cyc); break;
        case DSH_WR_NC_PUSH: rc=tgen_run_write_fence_timed(&d->h,pa,DEV_SEED_PAT,TGEN_HINT_WR_NC_PUSH,th,&st,&cyc); break;
        default:             return;
    }
    if (rc!=0) g_seed_err++;
    else { g_seed_ns_sum += (double)tgen_cycles_to_ns(cyc); g_seed_n++; }
}

/* Device SEED: establish start state in DCOH. target_hdm ONLY from target_hdm_for.
 * Seeding only needs the line to END in the requested DCOH state, so we use a
 * plain (untimed) op: WR_OWNED lands Modified, RD_SHARED lands Shared, flush
 * lands Invalid. No write-read/-fence needed here. */
void dev_seed_line(dev_ctx_t*d,const cfg_t*c,uint64_t pa){
    tgen_status_t st; int th=target_hdm_for(c);
    if (c->dev_start_hint!=DSH_AUTO){ dev_seed_line_hint(d,c->dev_start_hint,pa,th); return; }
    switch(c->start_state){
        case ST_I:  tgen_ext_flush_line(&d->h,pa,th,&st); break;                                  /* DCOH -> I */
        case ST_SE:
        case ST_SD: /* unreachable: Sd requires a host start_node (parse_args) */
        case ST_S:  tgen_run_read(&d->h,pa,1,LINE_SIZE,TGEN_HINT_RD_SHARED,th,&st); break;         /* DCOH -> S */
        case ST_E:  tgen_run_read(&d->h,pa,1,LINE_SIZE,TGEN_HINT_RD_OWNED ,th,&st); break;         /* DCOH -> E */
        case ST_M:  tgen_run_write(&d->h,pa,DEV_SEED_PAT,0,1,LINE_SIZE,TGEN_HINT_WR_OWNED,th,&st); break; /* DCOH -> M */
    }
}

/* Device MEASURE (per-op): timed op via tgen; returns FPGA cycles, *ns_out=ns.
 * A device WRITE is timed as write+fence by default (NOT write+read) — see
 * tgen_run_write_fence_timed. Used in the per-op (random-order) fallback.
 *
 * c->wstrb reaches the TIMED WRITE and nothing else in this file: the seed
 * (dev_seed_line / dev_seed_page), the CLST positive control and every flush
 * keep their own full-line configs. That separation is a hard gate of the
 * partial-write design spec, not a style choice — a seed that inherited the
 * mask would leave the unselected bytes holding a device pattern, and the
 * byte-correctness check would then pass while proving nothing. */
/* Every measured device WRITE issued so far -- exactly the writes that carry
 * c->wstrb. The --pmon-dump rpt line reports it per phase, so a runner can hold
 * the port-1 partial-beat counter (TGEN_PW_PBEATS) to it. */
static uint64_t g_meas_wr;
uint64_t dev_measured_writes(void){ return g_meas_wr; }

uint64_t dev_measure_line(dev_ctx_t*d,const cfg_t*c,uint64_t pa,int t,int line,uint64_t*ns_out){
    (void)t;(void)line;
    tgen_status_t st; uint32_t cyc=0; int th=target_hdm_for(c);
    if      (c->op==OP_R) tgen_run_read_timed(&d->h,pa,d->rd_hint,th,&st,&cyc);
    else if (c->op==OP_F) tgen_ext_flush_line_timed(&d->h,pa,th,&st,&cyc);   /* CleanEvict* eviction round trip */
    else if (c->timing_plain)
        tgen_run_write_batch_timed_wstrb(&d->h,pa,DEV_MEAS_PAT,0,1,LINE_SIZE,
                                         d->wr_hint,th,c->wstrb,&st,&cyc);
    else tgen_run_write_fence_timed_wstrb(&d->h,pa,DEV_MEAS_PAT,d->wr_hint,th,
                                          c->wstrb,&st,&cyc);
    if (c->op==OP_W) g_meas_wr++;
    *ns_out = tgen_cycles_to_ns(cyc);
    return cyc;
}

/* Device SEED, batched: establish start state on @n consecutive lines from @pa0
 * in ONE traffic-generator task (default mode; final state is order-independent
 * so no serialization needed). ST_I flushes per line (no batched flush op). */
void dev_seed_page(dev_ctx_t*d,const cfg_t*c,uint64_t pa0,uint32_t n){
    tgen_status_t st; int th=target_hdm_for(c);
    /* A hint-driven seed is timed per line (G10), so it does not batch. The
     * end state is order-independent either way, and this path only runs when
     * the OP is a device op -- block C's op is a host read, so it never does. */
    if (c->dev_start_hint!=DSH_AUTO){
        for (uint32_t k=0;k<n;k++) dev_seed_line_hint(d,c->dev_start_hint,pa0+(uint64_t)k*LINE_SIZE,th);
        return;
    }
    switch(c->start_state){
        case ST_I:  for(uint32_t k=0;k<n;k++) tgen_ext_flush_line(&d->h,pa0+(uint64_t)k*LINE_SIZE,th,&st); break;
        case ST_SE:
        case ST_SD: /* unreachable: Sd requires a host start_node (parse_args) */
        case ST_S:  tgen_run_read(&d->h,pa0,n,LINE_SIZE,TGEN_HINT_RD_SHARED,th,&st); break;
        case ST_E:  tgen_run_read(&d->h,pa0,n,LINE_SIZE,TGEN_HINT_RD_OWNED ,th,&st); break;
        case ST_M:  tgen_run_write(&d->h,pa0,DEV_SEED_PAT,0,n,LINE_SIZE,TGEN_HINT_WR_OWNED,th,&st); break;
    }
}

/* Device MEASURE, batched: time @n ops over consecutive lines from @pa0 as ONE
 * serialized task (read: SERIALIZE; write: SERIALIZE|FENCE_WRITES = write-fence).
 * Returns per-op FPGA cycles; *ns_out = per-op ns. */
uint64_t dev_measure_page(dev_ctx_t*d,const cfg_t*c,uint64_t pa0,uint32_t n,uint64_t*ns_out){
    tgen_status_t st; uint32_t cyc=0; int th=target_hdm_for(c);
    if (c->op==OP_R) tgen_run_read_batch_timed(&d->h,pa0,n,LINE_SIZE,d->rd_hint,th,&st,&cyc);
    else if (c->timing_plain)
        tgen_run_write_batch_timed_wstrb(&d->h,pa0,DEV_MEAS_PAT,0x40,n,LINE_SIZE,
                                         d->wr_hint,th,c->wstrb,&st,&cyc);
    else tgen_run_write_fence_batch_timed_wstrb(&d->h,pa0,DEV_MEAS_PAT,0x40,n,
                                                LINE_SIZE,d->wr_hint,th,c->wstrb,
                                                &st,&cyc);
    if (c->op==OP_W) g_meas_wr+=n;
    double per=(double)cyc/(double)n;
    uint64_t per_cyc=(uint64_t)(per+0.5);
    *ns_out=tgen_cycles_to_ns((uint32_t)per_cyc);
    return per_cyc;
}

/* Batched device timing is only valid in scan (consecutive) order. */
/* Flush is never batched: there is no serialized batched-flush timed primitive,
 * and per-op timing is what the eviction probe wants. */
int dev_batched(const cfg_t*c){ return is_dev(c->op_node) && c->sweep_mode==1 && c->dev_batch && c->op!=OP_F; }

int dev_open(dev_ctx_t*d, const cfg_t*c, FILE*rpt){
    memset(d,0,sizeof(*d)); d->hdm_node=-1;
    d->rd_hint=c->dev_rd_hint; d->wr_hint=c->dev_wr_hint;
    if (!cell_uses_device(c)) return 0;
    if (check_pcie_command(c->bdf)!=0) return -1;
    if (tgen_open(&d->h,c->bdf)!=0){ fprintf(stderr,"tgen_open(%s) failed\n",c->bdf); return -1; }
    if (avmm_check_version(c->bdf)!=0){ tgen_close(&d->h); return -1; }
    (void)tgen_check_ready(&d->h);
    d->opened=1;
    if (is_dev(c->home)){
        d->hdm_node = c->hdm_node;
        if (d->hdm_node<0 && hdm_discover(&d->hdm_node)!=0){
            fprintf(stderr,"hdm_discover failed\n"); tgen_close(&d->h); d->opened=0; return -1; }
        fprintf(rpt,"device: FPGA %s opened; HDM home node=%d; target_hdm=1\n",c->bdf,d->hdm_node);
    } else {
        fprintf(rpt,"device: FPGA %s opened; home is host DRAM; target_hdm=0\n",c->bdf);
    }
    return 0;
}
/* Both strobe banks go back to full line on the way out: the legacy launch path
 * arms bank 1 for every measured write and nothing else here clears it, and
 * the bank is sticky past process exit (ds 2026-09-11 §9). */
void dev_close(dev_ctx_t*d){ if(d->opened){ (void)tgen_pw_disarm(&d->h); tgen_close(&d->h); d->opened=0; } }

/* ── Task 6: CLST H2D-snoop capture phase ───────────────────────────────── */

/* CLST capture: one PA-filtered monitor session over the test buffer. Positive
 * control: device WR_OWNED on an adjacent line + a host access (MUST produce H2D
 * beats, proving the monitor+filter are live). Measurement: replay the case op
 * over the page's lines and count the H2D delta. Device/HDM cells only. */
void clst_phase(const cfg_t*c,dev_ctx_t*dev,const char*nm,FILE*rpt){
    page_t pg; if (page_alloc2(&pg,c,dev,0)!=0){ fprintf(rpt,"CLST: page_alloc failed\n"); return; }
    clst_mon_cfg_t mc={ .bdf=c->bdf, .filter_addr=(uint64_t)pg.phys, .filter_size=PAGE_SIZE,
                        .filter_noise=1, .beat_log=NULL, .trace=c->trace };
    /* HDM trace is left UNFILTERED (capture all DRAM beats) on purpose: the HDM
     * bus addr is device-offset space, so filtering by the CXL PA could silently
     * drop our own beats. Isolate the test lines in post by matching pg.phys>>6. */
    clst_mon_t*mon=clst_mon_start(&mc);
    if (!mon){ fprintf(rpt,"CLST: clst_mon_start failed (BAR? root?)\n"); page_free2(&pg); return; }
    usleep(300000);                       /* let the monitor go live */
    /* Phase-boundary stamps + host-op windows share one read-only BAR2 timer map
     * (the same 48b/400 MHz counter the unified trace timestamps with). Opened for
     * every --trace run so device corners also get phases_<corner>.csv. */
    struct avmm_mem tmr; int tmr_open=0;
    uint64_t ph_ctrl0=0,ph_ctrl1=0,ph_seed0=0,ph_seed1=0,ph_meas0=0,ph_meas1=0;
    if (c->trace && avmm_mem_open(&tmr,c->bdf,2,0)==0) tmr_open=1;
    #define STAMP(v) do{ if(tmr_open) clst_global_read_timer(&tmr,&(v)); }while(0)
    int th=target_hdm_for(c);
    tgen_status_t st; uint32_t cyc;
    /* ---- positive control on line 1 ---- */
    uint64_t before_ctrl=clst_mon_snoops(mon);
    STAMP(ph_ctrl0);
    for (int i=0;i<4;i++){
        tgen_run_write_fence_timed(&dev->h, pg.phys+LINE_SIZE, DEV_SEED_PAT, TGEN_HINT_WR_OWNED, th, &st, &cyc);
        usleep(100000);
        host_op_result_t r; host_load_cacheable(line_word0(&pg,1),&r);   /* host load snoops the device copy */
        usleep(100000);
        _mm_clflush((const void*)line_word0(&pg,1)); _mm_mfence();
        usleep(100000);
    }
    usleep(200000);
    uint64_t ctrl=clst_mon_snoops(mon)-before_ctrl;
    STAMP(ph_ctrl1);
    /* ---- measurement: replay the case op over the page lines ---- */
    uint64_t before_meas=clst_mon_snoops(mon);
    rng_t rng={ c->seed?c->seed:0xC15700ULL };
    int per=c->iters<(int)LINES_PER_PAGE?c->iters:(int)LINES_PER_PAGE;
    int perm[LINES_PER_PAGE]; fill_order(perm,per,&rng,c->sweep_mode);
    STAMP(ph_seed0);
    /* Seed all lines first (host ST_S needs a post-seed batch step). */
    if (!is_dev(c->start_node)){
        for (int k=0;k<per;k++){
            host_op_result_t r; volatile uint64_t*w=line_word0(&pg,perm[k]);
            if(c->start_state==ST_M) host_store_cacheable(w,m_pat(0,perm[k]),&r);
            else if(c->start_state==ST_SE||c->start_state==ST_S||c->start_state==ST_E||c->start_state==ST_SD) host_load_cacheable(w,&r);
            else { _mm_clflush((const void*)w); _mm_mfence(); }
        }
        _mm_mfence();
        if (c->start_state==ST_S)       build_host_shared(dev,c,&pg,per);  /* E -> sole-sharer S */
        else if (c->start_state==ST_SD) host_share_with_dev(dev,c,&pg,per);/* E -> S + device S  */
    }
    STAMP(ph_seed1);
    /* Task 4 (Gap D): on host-op corners with --trace, stamp each measured host
     * op in the FPGA timer frame. CLST_GLOBAL_TIMER is the SAME free-running 48b
     * / 400 MHz counter the unified trace timestamps with (clst_mon_start did a
     * RESET+START on it via clst_monitor_enable), so [t_start,t_end] read around
     * the op land directly in the trace frame -- the bucket-6 analysis can then
     * test whether an HDM AW writeback beat falls inside a host-read window. The
     * two timer reads bracket measure_line OUTSIDE its rdtscp latency bracket, and
     * this is the CLST replay phase (not timed_phase), so latencies.csv is
     * untouched. Uses a private BAR2 mapping; the clst_mon poll thread only READS
     * the same counter. Access copied from src/lat_breakdown/pld_clock_calib.c. */
    int win_host = c->trace && !is_dev(c->op_node);
    int win_ok=0; uint64_t (*hwin)[2]=NULL;
    if (win_host && tmr_open){                         /* reuse the shared timer map */
        hwin=calloc((size_t)per,sizeof(*hwin));
        if (hwin) win_ok=1;
        else fprintf(rpt,"CLST: host-window stamp alloc failed; skipping host_win dump\n");
    } else if (win_host && !tmr_open){
        fprintf(rpt,"CLST: timer map unavailable; skipping host_win dump\n");
    }
    STAMP(ph_meas0);
    for (int k=0;k<per;k++){
        uint64_t pa=pg.phys+(uintptr_t)perm[k]*LINE_SIZE;
        if (is_dev(c->start_node)) dev_seed_line(dev,c,pa);
        uint64_t ns;
        if (is_dev(c->op_node)) (void)dev_measure_line(dev,c,pa,0,perm[k],&ns);
        else { uint64_t v; uint64_t t0=0,t1=0;
               if (win_ok) clst_global_read_timer(&tmr,&t0);
               (void)measure_line(&pg,perm[k],0,c->op,&v);
               if (win_ok){ clst_global_read_timer(&tmr,&t1); hwin[k][0]=t0; hwin[k][1]=t1; } }
    }
    STAMP(ph_meas1);
    usleep(200000);
    uint64_t h2d=clst_mon_snoops(mon)-before_meas;
    uint64_t per_ch[CLST_MON_NUM_CHANNELS]={0}; clst_mon_snoops_per_channel(mon,per_ch);
    /* Dump the unified CLST+HDM+TGEN event trace before stop frees the buffer.
     * page PA is logged so the post-analysis can isolate the test lines
     * (HDM/CLST/TGEN addr == pg.phys>>6 on this build). */
    if (c->trace){
        char tpath[1200];
        snprintf(tpath,sizeof tpath,"%s/trace_%s.csv",c->out_dir,nm);
        if (clst_mon_dump_trace(mon,tpath)!=0)
            fprintf(rpt,"CLST: unified trace dump to %s failed\n",tpath);
        else {
            unsigned long base_ln=(unsigned long)((uint64_t)pg.phys>>6);
            unsigned long clst_lines=(unsigned long)(PAGE_SIZE/LINE_SIZE);
            fprintf(rpt,"CLST: unified event trace -> %s (test line addr = 0x%lx>>6 = 0x%lx; "
                    "hdm_addr_en=0 clst_filt_addr=0x%lx clst_filt_lines=%lu)\n",
                    tpath,(unsigned long)pg.phys,base_ln,base_ln,clst_lines);
            printf("TRACE case=%s file=%s test_line_addr=0x%lx hdm_addr_en=0 "
                   "clst_filt_addr=0x%lx clst_filt_lines=%lu\n",
                   nm,tpath,base_ln,base_ln,clst_lines);
        }
    }
    if (c->trace){
        /* Explicit control/seed/measure boundaries in the trace timer frame, so the
         * per-op analyzer no longer guesses with a time-gap heuristic. */
        char ppath[1200];
        snprintf(ppath,sizeof ppath,"%s/phases_%s.csv",c->out_dir,nm);
        FILE*pf=fopen(ppath,"w");
        if (pf){
            fprintf(pf,"phase,t_start_cycles,t_end_cycles\n");
            fprintf(pf,"control,%llu,%llu\n",(unsigned long long)ph_ctrl0,(unsigned long long)ph_ctrl1);
            fprintf(pf,"seed,%llu,%llu\n",   (unsigned long long)ph_seed0,(unsigned long long)ph_seed1);
            fprintf(pf,"measure,%llu,%llu\n",(unsigned long long)ph_meas0,(unsigned long long)ph_meas1);
            fclose(pf);
            printf("PHASES case=%s file=%s\n",nm,ppath);
        } else fprintf(rpt,"CLST: phases dump to %s failed: %s\n",ppath,strerror(errno));
    }
    /* Task 4 (Gap D): per-op host window in the FPGA timer frame (cycles of the
     * same 48b/400 MHz counter as trace_<corner>.csv's ts_cycles; ts_ns = cyc/0.4).
     * Dumped before clst_mon_stop so pg.phys is still valid.
     * CAVEAT: each clst_global_read_timer() is itself a BAR read (~hundreds ns),
     * so t_start is padded by ~one MMIO read and t_end by ~half. The analyzer
     * should treat [t_start,t_end] edges as +/- one MMIO-read of uncertainty (not
     * hard bounds) when deciding whether an HDM AW beat falls inside the host op. */
    if (win_ok){
        char wpath[1200];
        snprintf(wpath,sizeof wpath,"%s/host_win_%s.csv",c->out_dir,nm);
        FILE*wf=fopen(wpath,"w");
        if (!wf) fprintf(rpt,"CLST: host_win dump to %s failed: %s\n",wpath,strerror(errno));
        else {
            fprintf(wf,"case,op_idx,line_idx,pa,t_start_cycles,t_end_cycles\n");
            for (int k=0;k<per;k++)
                fprintf(wf,"%s,%d,%d,0x%lx,%lu,%lu\n",nm,k,perm[k],
                        (unsigned long)(pg.phys+(uintptr_t)perm[k]*LINE_SIZE),
                        (unsigned long)hwin[k][0],(unsigned long)hwin[k][1]);
            fclose(wf);
            fprintf(rpt,"CLST: host-op window stamps -> %s (FPGA timer frame, %d ops)\n",wpath,per);
            printf("HOSTWIN case=%s file=%s ops=%d\n",nm,wpath,per);
        }
    }
    if (tmr_open) avmm_mem_close(&tmr);
    #undef STAMP
    if (hwin) free(hwin);
    clst_mon_stop(mon);
    uint64_t saved_phys = (uint64_t)pg.phys;
    page_free2(&pg);
    const char*gate = ctrl>0 ? "PASS" : "FAIL";
    fprintf(rpt,"\n==== CLST H2D snoop capture (filter PA=0x%lx %u B) ====\n"
                "  positive control = %lu beats [instrument %s]\n"
                "  MEASUREMENT h2d = %lu beats over %d measured ops\n"
                "  per-channel: td0=%lu td1=%lu th0=%lu th1=%lu\n",
            (unsigned long)saved_phys,PAGE_SIZE,(unsigned long)ctrl,gate,(unsigned long)h2d,per,
            (unsigned long)per_ch[0],(unsigned long)per_ch[1],(unsigned long)per_ch[2],(unsigned long)per_ch[3]);
    printf("CLST case=%s h2d=%lu control=%lu td0=%lu td1=%lu th0=%lu th1=%lu\n",
           nm,(unsigned long)h2d,(unsigned long)ctrl,
           (unsigned long)per_ch[0],(unsigned long)per_ch[1],(unsigned long)per_ch[2],(unsigned long)per_ch[3]);
    fflush(stdout);
}
