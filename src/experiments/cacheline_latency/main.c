/*
 * main.c — cacheline_state_latency: argument parsing, corner naming, and the
 * run dispatch that drives all four instruments over one coherence corner.
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * Seeds one line into {I, S/E, M} on start_state_node, times ONE cacheable
 * load/store on op_node, then replays the measured op under the oq3 4-pass
 * WORK-IDLE CHA-PMON method to explain the host coherence. v1 = host DRAM home.
 *
 * Case name: {home}.{start_node}_{start_state}.{op_node}_{op}  e.g. S0.S1_M.S0_R
 *
 * OWNS: usage/parse_args and the parse helpers, the corner-name and cfg_t
 * accessors every other file reads, topology validation, HW-prefetcher and
 * core-clock save/restore, --dry-run's plan print, and main()'s phase order
 * (timed -> PMON -> CLST).
 *
 * DOES NOT OWN: any measurement. The timed host op lives in host_arm.c, the
 * traffic-generator ops in device_arm.c, the counter machinery in pmon_figs.c
 * and every report line in report.c. main() only sequences them.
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
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_log.h"
#include "device/traffic_generator.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "device/clst_mon.h"
#include "device/avmm.h"
#include "device/clst_monitor_host.h"   /* clst_global_read_timer + CLST_OFF_GLOBAL_TIMER (host-window stamp) */

#include "csl_internal.h"

#define MSR_MISC_FEATURE_CONTROL 0x1A4
/* bits 0-3: L2 HWP | L2 adj | DCU | DCU-IP, plus BIT 5 = L2 AMP (1 = disable).
 *
 * 0x2F, NOT 0x0F. Bit 5 is load-bearing and was missing until 2026-08-09.
 * Measured that day on S0.S0_I.S0_R, everything else identical:
 *
 *     AMP left enabled (bit 5 clear) :  25  25  25 ns
 *     AMP disabled     (bit 5 set)   : 118 120 123 ns
 *
 * A 5x error, and the WRONG number is the plausible-looking one — 25 ns reads
 * as an L2 hit, not as an obviously broken DRAM read. The AMP prefetcher pulls
 * whole pages, which is also the documented source of the fake ~50 ns "remote"
 * loads.
 *
 * This box currently boots with 0x1a4 = 0x20 on every core (AMP already off),
 * so 0x0F and 0x2F give the same result here and the old mask was right BY
 * LUCK. On a machine booting with 0x1a4 = 0, every host latency this tool
 * produced would silently have been a prefetcher measurement. */
#define PREFETCH_DISABLE_ALL     0x2FULL

/* The corner vocabulary — state_str/state_tag/op_str/home_str/node_str,
 * is_dev, case_name and the parse_* helpers — moved verbatim to L2:
 * src/coherence/corner.c. Every recorded corner name is bit-for-bit that
 * code's output, and corner_test pins it. */

static void usage(const char*a0){
    fprintf(stderr,
      "Usage: sudo %s --home S0|S1|HDM --start-node S0|S1|CXL --start-state I|S/E|S|E|M|Sd\n"
      "          --op-node S0|S1|CXL --op R|W|F  (F=device flush/CleanEvict*, --op-node CXL)\n"
      "          [--tests N] [--iters N] [--seed S]\n"
      "          [--cpu-s0 C] [--cpu-s1 C] [--node-s0 N] [--node-s1 N]\n"
      "          [--pmon-reps N] [--pmon-raw] [--pmon-idle spin|matched] [--pmon-cha-calib] [--cha-bucket N] [--cha-pin IDX] [--multi-page] [--no-full] [--dry-run]\n"
      "          [--trace]  (capture HDM+TGEN unified event trace in clst_phase -> <out-dir>/trace_<corner>.csv)\n"
      "          [--pmon-dump]  (needs --pmon-cha-calib; also write <out-dir>/raw_pmon.csv: every PMON WORK/IDLE pair at the pinned CHA plus the M2M/iMC socket figures -- WORK, IDLE and the SIGNED net, never clipped -- and a measured-write count line in result.rpt)\n"
      "          [--sweep-mode random|scan] [--prefetch on|off] [--freq-pin on|off]\n"
      "          --out-dir DIR\n"
      "          [--bdf BDF] [--hdm-node N] [--dev-rd-hint nc|shared|owned]\n"
      "          [--dev-wr-hint nc|owned|nc_push] [--dev-batch on|off]\n"
      "          [--wstrb full64|lo8|lo32|lo63|hi8|alternating32|0xHEX]  (AXI byte strobe of the TIMED device write ONLY; anything but full64 makes the IP emit the PARTIAL opcode -- nc becomes WOWrInv, nc_push becomes WrInv -- and needs a bitstream with TGEN_PW_ID)\n"
      "          [--timing-mode fenced|plain]  (device write only: fenced adds a Write-Barrier after every write and carries its AW->B; plain does not. Two measurements, not one with an offset)\n"
      "          [--s-construct device|evict|two_core|mature] [--cosharer-s0 C] [--cosharer-s1 C] [--thrash-mb N]\n"
      "          [--m-construct dram|fwd]  (host-M build; fwd = home-socket store first, so the start-node RFO is served by a forward and allocates a HitMe entry)\n"
      "          [--i-construct plain|read|write]  (host-I build; plain = CLFLUSH only and leaves the home's in-memory directory alone -- read/write make the START NODE's socket the directory lever)\n"
      "          [--dev-start-hint nc|shared|owned|wr-nc|wr-owned|wr-nc_push]  (which DEVICE op builds a device start state; needs --start-node CXL. Default auto = the historical state-driven seed. The three that end Invalid -- nc/wr-nc/wr-nc_push -- are one corner string and three different things at the home, which is the whole point)\n"
      "          (defaults: sweep-mode=scan, prefetch=off, freq-pin=on, dev-batch=on, s-construct=two_core)\n"
      "          (device/HDM cells need a working FPGA BAR; pure host cells do not)\n",a0);
}

static int parse_args(int argc,char**argv,cfg_t*c){
    memset(c,0,sizeof(*c));
    c->tests=64; c->iters=64; c->seed=0;
    c->cpu_s0=0; c->cpu_s1=32; c->node_s0=0; c->node_s1=1;
    c->pmon_reps=5; c->pmon_raw=0; c->pmon_idle_matched=0; c->cha_pin=-1; c->pmon_cha_calib=0; c->pmon_trim=TRIM_PCT; c->cha_bucket=0;
    c->full=1;                           /* default: full PMON (incl. PASS_A snoops_sent splits + PASS_D req_*); --no-full to trim */
    c->sweep_mode=1; c->no_prefetch=1;   /* defaults: scan mode + HW prefetch OFF */
    c->freq_pin=1;                       /* default: pin core clocks (TSC bracket is core-cycle-fixed) */
    c->dev_batch=1;                      /* default: serialized-batch device ops  */
    c->s_construct=2;                    /* default: device-free same-socket two_core host-S build */
    c->m_construct=0;                    /* default: dram (plain remote store; no HitMe entry) */
    c->i_construct=LS_I_PLAIN;           /* default: plain (CLFLUSH only) -- every corner before 2026-09-04 */
    c->dev_start_hint=DSH_AUTO;          /* default: the historical state-driven device seed */
    c->cosh_s0=-1; c->cosh_s1=-1;        /* two_core co-sharer cores: -1 = auto (cpu_s{0,1}+2) */
    c->op_cpu=-1;                        /* op core override: -1 = use node_cpu(op_node) */
    c->thrash_mb=64;                     /* evict construction: 64 MB > 60 MB LLC drops the co-sharer */
    c->bdf="0000:bd:00.1"; c->hdm_node=-1; c->dev_rd_hint=TGEN_HINT_RD_SHARED; c->dev_wr_hint=TGEN_HINT_WR_OWNED;
    int H=0,SN=0,SS=0,ON=0,OP=0;
    for (int i=1;i<argc;i++){ const char*k=argv[i];
        #define NEXT() (i+1<argc?argv[++i]:NULL)
        if      (!strcmp(k,"--home"))        { const char*v=NEXT(); if(!v||parse_home(v,&c->home))        return -1; H=1; }
        else if (!strcmp(k,"--start-node"))  { const char*v=NEXT(); if(!v||parse_node(v,&c->start_node))  return -1; SN=1;}
        else if (!strcmp(k,"--start-state")) { const char*v=NEXT(); if(!v||parse_state(v,&c->start_state))return -1; SS=1;}
        else if (!strcmp(k,"--op-node"))     { const char*v=NEXT(); if(!v||parse_node(v,&c->op_node))     return -1; ON=1;}
        else if (!strcmp(k,"--op"))          { const char*v=NEXT(); if(!v||parse_op(v,&c->op))            return -1; OP=1;}
        else if (!strcmp(k,"--tests"))       { const char*v=NEXT(); if(!v)return -1; c->tests=atoi(v); }
        else if (!strcmp(k,"--iters"))       { const char*v=NEXT(); if(!v)return -1; c->iters=atoi(v); }
        else if (!strcmp(k,"--seed"))        { const char*v=NEXT(); if(!v)return -1; c->seed=strtoull(v,NULL,0); }
        else if (!strcmp(k,"--cpu-s0"))      { const char*v=NEXT(); if(!v)return -1; c->cpu_s0=atoi(v); }
        else if (!strcmp(k,"--cpu-s1"))      { const char*v=NEXT(); if(!v)return -1; c->cpu_s1=atoi(v); }
        else if (!strcmp(k,"--op-cpu"))      { const char*v=NEXT(); if(!v)return -1; c->op_cpu=atoi(v); }
        else if (!strcmp(k,"--node-s0"))     { const char*v=NEXT(); if(!v)return -1; c->node_s0=atoi(v); }
        else if (!strcmp(k,"--node-s1"))     { const char*v=NEXT(); if(!v)return -1; c->node_s1=atoi(v); }
        else if (!strcmp(k,"--pmon-reps"))   { const char*v=NEXT(); if(!v)return -1; c->pmon_reps=atoi(v); }
        else if (!strcmp(k,"--pmon-raw"))    { c->pmon_raw=1; }
        else if (!strcmp(k,"--pmon-dump"))   { c->pmon_dump=1; }
        else if (!strcmp(k,"--cha-pin"))     { const char*v=NEXT(); if(!v)return -1; c->cha_pin=atoi(v); }
        else if (!strcmp(k,"--pmon-idle"))   { const char*v=NEXT(); if(!v)return -1;
            if      (!strcmp(v,"matched")) c->pmon_idle_matched=1;
            else if (!strcmp(v,"spin"))    c->pmon_idle_matched=0;
            else { fprintf(stderr,"--pmon-idle must be spin|matched\n"); return -1; } }
        else if (!strcmp(k,"--pmon-cha-calib")) { c->pmon_cha_calib=1; }
        else if (!strcmp(k,"--pmon-trim"))   { const char*v=NEXT(); if(!v)return -1; c->pmon_trim=atoi(v); }
        else if (!strcmp(k,"--cha-bucket"))  { const char*v=NEXT(); if(!v)return -1; c->cha_bucket=atoi(v); }
        else if (!strcmp(k,"--prefetch")) { const char*v=NEXT(); if(!v)return -1;
            if(!strcmp(v,"on")) c->no_prefetch=0; else if(!strcmp(v,"off")) c->no_prefetch=1;
            else { fprintf(stderr,"bad --prefetch %s (on|off)\n",v); return -1; } }
        else if (!strcmp(k,"--freq-pin")) { const char*v=NEXT(); if(!v)return -1;
            if(!strcmp(v,"on")) c->freq_pin=1; else if(!strcmp(v,"off")) c->freq_pin=0;
            else { fprintf(stderr,"bad --freq-pin %s (on|off)\n",v); return -1; } }
        else if (!strcmp(k,"--sweep-mode")) { const char*v=NEXT(); if(!v)return -1;
            if(!strcmp(v,"random")) c->sweep_mode=0; else if(!strcmp(v,"scan")) c->sweep_mode=1;
            else { fprintf(stderr,"bad --sweep-mode %s (random|scan)\n",v); return -1; } }
        else if (!strcmp(k,"--dev-batch")) { const char*v=NEXT(); if(!v)return -1;
            if(!strcmp(v,"on")) c->dev_batch=1; else if(!strcmp(v,"off")) c->dev_batch=0;
            else { fprintf(stderr,"bad --dev-batch %s (on|off)\n",v); return -1; } }
        else if (!strcmp(k,"--s-construct")) { const char*v=NEXT(); if(!v)return -1;
            if(!strcmp(v,"device")) c->s_construct=0; else if(!strcmp(v,"evict")) c->s_construct=1;
            else if(!strcmp(v,"two_core")) c->s_construct=2;
            else if(!strcmp(v,"mature")) c->s_construct=3;
            else { fprintf(stderr,"bad --s-construct %s (device|evict|two_core|mature)\n",v); return -1; } }
        else if (!strcmp(k,"--m-construct")) { const char*v=NEXT(); if(!v)return -1;
            if(!strcmp(v,"dram")) c->m_construct=0; else if(!strcmp(v,"fwd")) c->m_construct=1;
            else { fprintf(stderr,"bad --m-construct %s (dram|fwd)\n",v); return -1; } }
        else if (!strcmp(k,"--i-construct")) { const char*v=NEXT(); if(!v)return -1;
            if      (!strcmp(v,"plain")) c->i_construct=LS_I_PLAIN;
            else if (!strcmp(v,"read"))  c->i_construct=LS_I_READ;
            else if (!strcmp(v,"write")) c->i_construct=LS_I_WRITE;
            else { fprintf(stderr,"bad --i-construct %s (plain|read|write)\n",v); return -1; } }
        else if (!strcmp(k,"--dev-start-hint")) { const char*v=NEXT(); if(!v)return -1;
            if      (!strcmp(v,"nc"))         c->dev_start_hint=DSH_NC;
            else if (!strcmp(v,"shared"))     c->dev_start_hint=DSH_SHARED;
            else if (!strcmp(v,"owned"))      c->dev_start_hint=DSH_OWNED;
            else if (!strcmp(v,"wr-nc"))      c->dev_start_hint=DSH_WR_NC;
            else if (!strcmp(v,"wr-owned"))   c->dev_start_hint=DSH_WR_OWNED;
            else if (!strcmp(v,"wr-nc_push")) c->dev_start_hint=DSH_WR_NC_PUSH;
            else { fprintf(stderr,"bad --dev-start-hint %s (nc|shared|owned|wr-nc|wr-owned|wr-nc_push)\n",v); return -1; } }
        else if (!strcmp(k,"--cosharer-s0")) { const char*v=NEXT(); if(!v)return -1; c->cosh_s0=atoi(v); }
        else if (!strcmp(k,"--cosharer-s1")) { const char*v=NEXT(); if(!v)return -1; c->cosh_s1=atoi(v); }
        else if (!strcmp(k,"--thrash-mb")) { const char*v=NEXT(); if(!v)return -1; c->thrash_mb=atoi(v); }
        else if (!strcmp(k,"--trace"))       { c->trace=1; }
        else if (!strcmp(k,"--multi-page"))  { c->multi_page=1; }
        else if (!strcmp(k,"--full"))        { c->full=1; }
        else if (!strcmp(k,"--no-full"))     { c->full=0; }
        else if (!strcmp(k,"--dry-run"))     { c->dry_run=1; }
        else if (!strcmp(k,"--out-dir"))     { const char*v=NEXT(); if(!v)return -1; snprintf(c->out_dir,sizeof(c->out_dir),"%s",v); }
        else if (!strcmp(k,"--bdf"))      { const char*v=NEXT(); if(!v)return -1; c->bdf=v; }
        else if (!strcmp(k,"--hdm-node")) { const char*v=NEXT(); if(!v)return -1; c->hdm_node=atoi(v); }
        else if (!strcmp(k,"--dev-rd-hint")){ const char*v=NEXT(); if(!v)return -1;
            if(!strcmp(v,"nc"))c->dev_rd_hint=TGEN_HINT_RD_NC; else if(!strcmp(v,"shared"))c->dev_rd_hint=TGEN_HINT_RD_SHARED;
            else if(!strcmp(v,"owned"))c->dev_rd_hint=TGEN_HINT_RD_OWNED; else {fprintf(stderr,"bad --dev-rd-hint %s\n",v);return -1;} }
        else if (!strcmp(k,"--dev-wr-hint")){ const char*v=NEXT(); if(!v)return -1;
            if(!strcmp(v,"nc"))c->dev_wr_hint=TGEN_HINT_WR_NC; else if(!strcmp(v,"owned"))c->dev_wr_hint=TGEN_HINT_WR_OWNED;
            else if(!strcmp(v,"nc_push"))c->dev_wr_hint=TGEN_HINT_WR_NC_PUSH; else {fprintf(stderr,"bad --dev-wr-hint %s\n",v);return -1;} }
        else if (!strcmp(k,"--wstrb")){ const char*v=NEXT(); if(!v)return -1;
            /* A name from the frozen mask_id list, or a raw 0x hex value. The
             * raw form exists for the offset sweeps the ds leaves open; the
             * NAMES are what the CSV column carries, so a raw value that does
             * not match one of them is reported as its hex. */
            uint64_t w = tgen_wstrb_from_name(v);
            if (!w && (v[0]=='0' && (v[1]=='x'||v[1]=='X'))) {
                char *end=NULL; w = strtoull(v+2,&end,16);
                if (!end || *end) { fprintf(stderr,"bad --wstrb %s\n",v); return -1; } }
            if (!w) { fprintf(stderr,"bad --wstrb %s (want full64|lo8|lo32|lo63|hi8|alternating32|0xHEX; an empty strobe is refused)\n",v); return -1; }
            c->wstrb = w; }
        else if (!strcmp(k,"--timing-mode")){ const char*v=NEXT(); if(!v)return -1;
            if(!strcmp(v,"fenced"))c->timing_plain=0; else if(!strcmp(v,"plain"))c->timing_plain=1;
            else {fprintf(stderr,"bad --timing-mode %s\n",v);return -1;} }
        else { fprintf(stderr,"unknown arg %s\n",k); return -1; }
        #undef NEXT
    }
    if (!(H&&SN&&SS&&ON&&OP) || c->out_dir[0]==0) return -1;
    /* --pmon-reps 0 skips the PMON replay: a latency-only cell (ds 2026-09-11
     * §5 keeps PMON as a separate matched-replay phase, not a cost on every
     * latency rep). */
    if (c->tests<1 || c->iters<1 || c->pmon_reps<0) return -1;
    if (c->pmon_dump && !c->pmon_cha_calib){
        fprintf(stderr,"--pmon-dump needs --pmon-cha-calib: it dumps the calibrated (or pinned) CHA\n");
        return -1; }
    if (c->cosh_s0<0) c->cosh_s0 = c->cpu_s0 + 2;   /* two_core co-sharer: a 2nd core on the socket */
    if (c->cosh_s1<0) c->cosh_s1 = c->cpu_s1 + 2;
    if (c->start_state==ST_SD && is_dev(c->start_node)){
        fprintf(stderr,"ERROR: --start-state Sd needs a host --start-node (the device is the implicit co-sharer)\n");
        return -1;
    }
    if (c->cha_pin>=0){
        if (c->cha_pin>=NUM_CHA){
            fprintf(stderr,"--cha-pin %d out of range (0..%d)\n",c->cha_pin,NUM_CHA-1); return -1; }
        if (!c->pmon_cha_calib){
            fprintf(stderr,"--cha-pin needs --pmon-cha-calib (it replaces the hammer)\n"); return -1; }
        if (c->cha_bucket<=0){
            /* Without a bucket the pin only changes which CHA is REPORTED; the
             * measured line still hashes wherever it hashes. Refuse rather than
             * emit a number whose label says the wrong thing. */
            fprintf(stderr,"--cha-pin needs --cha-bucket N: the bucket is what moves the\n"
                           "  measured lines onto the pinned CHA. Without it the pin would only\n"
                           "  relabel the report.\n"); return -1; }
    }
    if (c->m_construct==1){
        /* Every one of these is a refusal, not a fallback to dram: a fallback
         * would measure a HitMe MISS under a construction named for the hit. */
        if (c->start_state!=ST_M){
            fprintf(stderr,"ERROR: --m-construct fwd needs --start-state M\n"); return -1; }
        if (is_dev(c->start_node)){
            fprintf(stderr,"ERROR: --m-construct fwd needs a host --start-node (the forward source is a home-socket core)\n"); return -1; }
        if (is_dev(c->home)){
            fprintf(stderr,"ERROR: --m-construct fwd needs a host-DRAM --home (an HDM line has no home-socket cache to forward from)\n"); return -1; }
        if (c->start_node==c->home){
            fprintf(stderr,"ERROR: --m-construct fwd needs --start-node != --home: the forward that allocates the HitMe entry must cross sockets\n"); return -1; }
    }
    if (c->i_construct!=LS_I_PLAIN && c->start_state!=ST_I){
        /* A refusal, not a silent no-op: --i-construct names how the I state is
         * built, and accepting it on an M corner would record a construction in
         * the manifest that never ran. */
        fprintf(stderr,"ERROR: --i-construct read|write needs --start-state I\n"); return -1; }
    if (c->dev_start_hint!=DSH_AUTO){
        /* Both are refusals rather than a silent correction: the corner string
         * is the join key of every recorded CSV, so a hint that does not end in
         * the state the name claims would file the run under a lie. */
        if (!is_dev(c->start_node)){
            fprintf(stderr,"ERROR: --dev-start-hint names a DEVICE op; use --start-node CXL\n"); return -1; }
        state_e want = dev_start_hint_state(c->dev_start_hint);
        if (c->start_state!=want){
            fprintf(stderr,"ERROR: --dev-start-hint %s leaves the device in %s, but --start-state is %s\n",
                    dev_start_hint_str(c->dev_start_hint), state_str(want), state_str(c->start_state));
            return -1; } }
    if (c->op==OP_F && !is_dev(c->op_node)){
        fprintf(stderr,"ERROR: --op F (flush) is a device op; use --op-node CXL\n");
        return -1;
    }
    if (c->iters>(int)LINES_PER_PAGE && !c->multi_page){
        fprintf(stderr,"ERROR: iters>%u requires --multi-page (no-reuse rule)\n",LINES_PER_PAGE);
        return -1;
    }
    return 0;
}

int node_numa(const cfg_t*c,loc_e n){ return n==LOC_S0?c->node_s0 : n==LOC_S1?c->node_s1 : -1; }
int node_cpu (const cfg_t*c,loc_e n){ return n==LOC_S0?c->cpu_s0  : n==LOC_S1?c->cpu_s1  : -1; }
/* The host op core: --op-cpu override if set, else the op_node's default core.
 * Device ops have no host core. Used everywhere the op pins/clocks a core, so
 * --op-cpu also gets freq-pin / prefetch-disable / ramp. */
int op_cpu_of(const cfg_t*c){ if(is_dev(c->op_node)) return -1; return c->op_cpu>=0 ? c->op_cpu : node_cpu(c,c->op_node); }
/* second core on socket n, the two_core build's co-sharer (distinct from node_cpu). */
int node_cosharer(const cfg_t*c,loc_e n){ return n==LOC_S0?c->cosh_s0 : n==LOC_S1?c->cosh_s1 : -1; }
int pages_needed(const cfg_t*c){ return c->multi_page?(int)((c->iters+LINES_PER_PAGE-1)/LINES_PER_PAGE):1; }

static const char *sweep_mode_str(int m){ return m==1?"scan":"random"; }

static void check_topology(const cfg_t*c,FILE*rpt){
    int n0=numa_node_of_cpu(c->cpu_s0), n1=numa_node_of_cpu(c->cpu_s1);
    if (n0!=c->node_s0) fprintf(rpt,"WARN cpu_s0=%d on node %d, expected %d\n",c->cpu_s0,n0,c->node_s0);
    if (n1!=c->node_s1) fprintf(rpt,"WARN cpu_s1=%d on node %d, expected %d\n",c->cpu_s1,n1,c->node_s1);
    if (numa_num_configured_nodes()<2) fprintf(rpt,"WARN <2 NUMA nodes; cross-socket cases degenerate\n");
    /* two_core host-S needs the co-sharer to be a DISTINCT core on the SAME socket
     * as the keeper (start_node), else the build is not a same-socket Shared state. */
    /* mature build kills HitMe with a home-socket touch; that touch only lands
     * at the home when the disposable (co-sharer) socket IS the home socket,
     * i.e. cross-socket-keeper host-DRAM corners. */
    if (c->start_state==ST_S && c->s_construct==3 &&
        (c->home==LOC_DEV || c->home==c->start_node))
        fprintf(rpt,"WARN --s-construct mature needs home == co-sharer socket "
                    "(cross-socket keeper, host-DRAM home); HitMe kill will not land\n");
    if (c->start_state==ST_S && c->s_construct==2){
        int ch0=numa_node_of_cpu(c->cosh_s0), ch1=numa_node_of_cpu(c->cosh_s1);
        if (c->cosh_s0==c->cpu_s0 || ch0!=c->node_s0)
            fprintf(rpt,"WARN cosharer-s0=%d not a distinct core on node %d (cpu_s0=%d); pass --cosharer-s0\n",c->cosh_s0,c->node_s0,c->cpu_s0);
        if (c->cosh_s1==c->cpu_s1 || ch1!=c->node_s1)
            fprintf(rpt,"WARN cosharer-s1=%d not a distinct core on node %d (cpu_s1=%d); pass --cosharer-s1\n",c->cosh_s1,c->node_s1,c->cpu_s1);
    }
}

/* HW-prefetcher control via MSR 0x1A4. Saved on disable, restored on every exit
 * (atexit + SIGINT/SIGTERM) so the machine is never left with prefetch off. */
typedef struct { int fd; int cpu; int active; uint64_t saved; } prefetch_ctl_t;
static prefetch_ctl_t g_pf[2];
static int            g_pf_n = 0;

static void prefetch_restore_all(void){
    for (int i = 0; i < g_pf_n; i++){
        if (g_pf[i].active && g_pf[i].fd >= 0){
            uint64_t v = g_pf[i].saved;
            /* direct pwrite: async-signal-safe. write_msr() calls perror() on
             * failure, which is unsafe in the SIGINT/SIGTERM restore path. */
            ssize_t _r = pwrite(g_pf[i].fd, &v, sizeof(v), (off_t)MSR_MISC_FEATURE_CONTROL);
            (void)_r;
        }
        g_pf[i].active = 0;
    }
}
/* Core-clock pin (cpufreq sysfs min=max) + turbo ramp now live in the shared
 * freqpin.{c,h} unit so latency_refs uses the same implementation; see
 * include/freqpin.h. The atexit/SIGINT restore below drives it. */
static void restore_sig(int sig){ prefetch_restore_all(); plat_cpu_freq_restore_all(); _exit(128 + sig); }
static void restore_atexit(void){ prefetch_restore_all(); plat_cpu_freq_restore_all(); }

/* Disable all 4 HW prefetchers on `cpu` (idempotent per cpu; best-effort). */
static void prefetch_disable_cpu(int cpu){
    for (int i = 0; i < g_pf_n; i++) if (g_pf[i].cpu == cpu) return;  /* already done */
    if (g_pf_n >= 2) return;
    int fd;
    if (open_msr_fd(&fd, (uint32_t)cpu) != 0){
        fprintf(stderr, "WARN --prefetch off: cannot open /dev/cpu/%d/msr "
                "(need root + `modprobe msr`); prefetch left ON\n", cpu);
        return;
    }
    prefetch_ctl_t *p = &g_pf[g_pf_n++];
    p->fd = fd; p->cpu = cpu;
    p->saved = read_msr(fd, MSR_MISC_FEATURE_CONTROL);
    write_msr(fd, MSR_MISC_FEATURE_CONTROL, p->saved | PREFETCH_DISABLE_ALL);
    p->active = 1;
}

static const char *i_construct_str(int m){
    return m==LS_I_WRITE?"write" : m==LS_I_READ?"read" : "plain";
}

static void print_plan(const cfg_t*c){
    char nm[64]; case_name(nm,sizeof(nm),c->home,c->start_node,c->start_state,c->op_node,c->op);
    printf("PLAN case=%s home=%s start_node=%s start_state=%s op_node=%s op=%s\n",
           nm,home_str(c->home),node_str(c->start_node),state_str(c->start_state),node_str(c->op_node),op_str(c->op));
    printf("PLAN tests=%d iters=%d pages_per_test=%d seed=%llu pmon_reps=%d pmon_raw=%d pmon_idle=%s cha_pin=%d sweep_mode=%s prefetch=%s freq_pin=%s s_construct=%s\n",
           c->tests,c->iters,pages_needed(c),(unsigned long long)c->seed,c->pmon_reps,c->pmon_raw,c->pmon_idle_matched?"matched":"spin",c->cha_pin,sweep_mode_str(c->sweep_mode),c->no_prefetch?"off":"on",c->freq_pin?"on":"off",
           c->s_construct==2?"two_core":c->s_construct==1?"evict":"device");
    printf("PLAN home_node=%d seed_cpu=%d(node%d) op_cpu=%d(node%d)\n",
           node_numa(c,c->home),node_cpu(c,c->start_node),node_numa(c,c->start_node),
           op_cpu_of(c),op_cpu_of(c)>=0?numa_node_of_cpu(op_cpu_of(c)):-1);
    printf("PLAN samples=%d (tests*iters)\n",c->tests*c->iters);
    printf("PLAN m_construct=%s pre_store_cpu=%d i_construct=%s dev_start_hint=%s\n", c->m_construct?"fwd":"dram",
           c->m_construct? node_cpu(c,c->home) : -1, i_construct_str(c->i_construct),
           dev_start_hint_str(c->dev_start_hint));
    /* The strobe is in the plan because the dry run is where a sweeper's
     * command line gets checked, and a mask silently dropped there would only
     * show up as a full-line number filed under a partial-write name. */
    printf("PLAN wstrb=0x%016llx mask_id=%s write_bytes=%u timing_mode=%s\n",
           (unsigned long long)tgen_wstrb_resolve(c->wstrb),
           tgen_wstrb_name(c->wstrb) ? tgen_wstrb_name(c->wstrb) : "custom",
           tgen_wstrb_bytes(c->wstrb), c->timing_plain ? "plain" : "fenced");
    if (is_dev(c->op_node))
        printf("PLAN dev_ctrl_cpu=%d dev_batch=%s (the core whose MMIO issues each device op; -1 = the seed core)\n",
               c->op_cpu, c->dev_batch ? "on" : "off");
    if (c->pmon_dump)
        printf("PLAN pmon_dump=%s/raw_pmon.csv (signed WORK/IDLE per pair, pinned CHA + M2M/iMC)\n",c->out_dir);
}
int main(int argc,char**argv){
    cfg_t c; if (parse_args(argc,argv,&c)!=0){ usage(argv[0]); return 2; }
    if (c.dry_run){ print_plan(&c); return 0; }
    host_timer_calibrate();
    if (numa_available()<0){ fprintf(stderr,"libnuma unavailable\n"); return 1; }
    if (mkdir_p(c.out_dir)!=0){ fprintf(stderr,"mkdir %s: %s\n",c.out_dir,strerror(errno)); return 1; }
    char nm[64]; case_name(nm,sizeof(nm),c.home,c.start_node,c.start_state,c.op_node,c.op);
    char rpt_path[1200],csv_path[1200];
    snprintf(rpt_path,sizeof(rpt_path),"%s/result.rpt",c.out_dir);
    snprintf(csv_path,sizeof(csv_path),"%s/latencies.csv",c.out_dir);
    FILE*rpt=fopen(rpt_path,"w"), *csv=fopen(csv_path,"w");
    if (!rpt||!csv){ fprintf(stderr,"open out: %s\n",strerror(errno)); return 1; }
    fprintf(rpt,"==== cacheline_state_latency ====\ncase: %s\n",nm);
    fprintf(rpt,"home=%s(node%d) start=%s@%s(cpu%d) op=%s@%s(cpu%d)\n",
        home_str(c.home),node_numa(&c,c.home),state_str(c.start_state),node_str(c.start_node),node_cpu(&c,c.start_node),
        op_str(c.op),node_str(c.op_node),op_cpu_of(&c));
    /* `pmon_raw` STAYS THE REQUESTED FLAG. It is an interface: the sweeper's
     * --resume path recovers a run's arguments by regex-ing this line
     * (cacheline_state_lat_sweep.py recover_params), and it recovers from one
     * host rpt and one device rpt into one shared arg block -- so publishing
     * the EFFECTIVE flag under this key would let a device corner (always
     * WORK-only) turn --pmon-raw on for every HOST corner of the resumed run,
     * silently changing what those cells measure.
     * The effective flag gets its OWN key instead: a device op runs WORK-only
     * whatever --pmon-raw said, and until 2026-09-03 nothing in the report said
     * so, which mislabelled every device corner as WORK-IDLE. */
    {   int eff_raw_hdr = c.pmon_raw || (is_dev(c.op_node) && !c.pmon_idle_matched);
        fprintf(rpt,"tests=%d iters=%d seed=%llu pmon_reps=%d pmon_raw=%d pmon_raw_effective=%d pmon_idle=%s cha_pin=%d tsc_per_ns=%.4f sweep=%s\n",
            c.tests,c.iters,(unsigned long long)c.seed,c.pmon_reps,c.pmon_raw,eff_raw_hdr,
            c.pmon_idle_matched?"matched":"spin",c.cha_pin,host_timer_tsc_per_ns(),sweep_mode_str(c.sweep_mode));
    }
    if (c.start_state==ST_S && !is_dev(c.start_node)){
        /* Guarded on the start NODE, not just the state: a CXL_S corner is the
         * DEVICE holding Shared, and printing "two_core co-sharer cpu-1" for it
         * describes a construction that never ran. */
        if      (c.s_construct==2) fprintf(rpt,"host-S construction: two_core (device-free, same-socket co-sharer cpu%d; keeper F + cosharer S)\n",node_cosharer(&c,c.start_node));
        else if (c.s_construct==1) fprintf(rpt,"host-S construction: evict (device-free, %d MB LLC thrash on co-sharer socket)\n",c.thrash_mb);
        else if (c.s_construct==3) fprintf(rpt,"host-S construction: mature (2x home-read + %d MB thrash; settled dir=S, no HitMe; NOTE thrash-on-home contaminates home PMON)\n",c.thrash_mb);
        else                       fprintf(rpt,"host-S construction: device (RdShared + CleanEvict)\n");
    }
    if (c.start_state==ST_I && !is_dev(c.start_node)){
        /* The I build is an INTERFACE for the reducer: it decides whether the
         * home's in-memory directory was a controlled variable in this run or
         * whatever the physical frame happened to carry.  It describes a HOST
         * seeding core, so it is not printed for a CXL start node -- that one
         * gets the device line below. */
        fprintf(rpt,"host-I construction: %s (%s; seeding core cpu%d on socket %s)\n",
                i_construct_str(c.i_construct),
                c.i_construct==LS_I_PLAIN ? "CLFLUSH only -- the home directory is NOT controlled"
                : c.i_construct==LS_I_READ ? "start-node LOAD then flush -- the directory ends up describing the START NODE'S socket"
                : "start-node STORE then flush -- a dirty writeback, which carries a directory update",
                node_cpu(&c,c.start_node), node_str(c.start_node));
    }
    if (is_dev(c.start_node)){
        /* Which device op built the start state. For I this is load-bearing:
         * a DCOH flush, a RdCurr, a WOWrInvF and an ItoMWr all end with the
         * device holding nothing and leave four different things at the home. */
        fprintf(rpt,"device start construction: %s (%s)\n",
                dev_start_hint_str(c.dev_start_hint),
                c.dev_start_hint==DSH_AUTO
                  ? "auto -- the historical state-driven seed: I=DCOH flush, S=RdShared, E=RdOwn, M=WOWrOwned"
                  : "explicit --dev-start-hint; the seed op is TIMED and its rc checked (ds G10)");
    }
    if (c.start_state==ST_M){
        if (c.m_construct==1)
            fprintf(rpt,"host-M construction: fwd (home-socket pre-store on cpu%d, then start-node store on cpu%d: the RFO is served by a forward -> HitMe entry expected)\n",
                    node_cpu(&c,c.home),node_cpu(&c,c.start_node));
        else
            fprintf(rpt,"host-M construction: dram (start-node store on cpu%d only: the RFO is served from memory -> no HitMe entry)\n",
                    node_cpu(&c,c.start_node));
    }
    check_topology(&c,rpt);
    if (cell_uses_device(&c))
        fprintf(rpt,"device hints: rd=%u wr=%u; op timing=%s; target_hdm=%d; dev_timing=%s\n",
                c.dev_rd_hint,c.dev_wr_hint, is_dev(c.op_node)?"fpga_cycles":"tsc", target_hdm_for(&c),
                dev_batched(&c)
                  ? (c.timing_plain ? "batched(serialized,scan; W=plain)"
                                    : "batched(serialized,scan; W=write-fence)")
                  : (c.timing_plain ? "per-op(W=plain)" : "per-op(W=write-fence)"));
    if (is_dev(c.op_node))
        fprintf(rpt,"device op control: dev_ctrl_cpu=%d dev_batch=%s (the core whose MMIO issues each device op; -1 = the seed core)\n",
                c.op_cpu, c.dev_batch ? "on" : "off");
    /* The strobe is part of the corner's identity, not a formatting detail:
     * the same hint under two strobes is two different D2H opcodes. Printed on
     * every device cell so a full-line row says so explicitly rather than by
     * omission. */
    if (cell_uses_device(&c) && c.op==OP_W){
        const char *mn = tgen_wstrb_name(c.wstrb);
        uint64_t    wr = tgen_wstrb_resolve(c.wstrb);
        fprintf(rpt,"device write strobe: mask_id=%s wstrb=0x%016llx write_bytes=%u"
                " op_expected=%s timing_mode=%s\n",
                mn ? mn : "custom", (unsigned long long)wr,
                tgen_wstrb_bytes(c.wstrb),
                wr == TGEN_WSTRB_FULL
                  ? (c.dev_wr_hint==TGEN_HINT_WR_NC_PUSH ? "ItoMWr"
                     : c.dev_wr_hint==TGEN_HINT_WR_NC ? "WOWrInvF" : "WOWrOwned")
                  : (c.dev_wr_hint==TGEN_HINT_WR_NC_PUSH ? "WrInv"
                     : c.dev_wr_hint==TGEN_HINT_WR_NC ? "WOWrInv" : "partial-owned(UNSPECIFIED)"),
                c.timing_plain ? "plain" : "fenced");
    }
    if (cell_uses_device(&c) && is_dev(c.op_node) && !dev_batched(&c) && c.tests > 32){
        fprintf(stderr,"WARN device cell, per-op timing with --tests %d: each device op is an MMIO+FPGA "
                "round-trip; this will be slow. Use --dev-batch on (default) or --tests 8-16.\n", c.tests);
        fprintf(rpt,"WARN device cell per-op (unbatched) with large --tests=%d (slow)\n", c.tests);
    }
    if (c.no_prefetch || c.freq_pin){
        atexit(restore_atexit);
        signal(SIGINT,  restore_sig);
        signal(SIGTERM, restore_sig);
    }
    if (c.no_prefetch){
        if (op_cpu_of(&c)>=0)             prefetch_disable_cpu(op_cpu_of(&c));
        if (node_cpu(&c,c.start_node)>=0) prefetch_disable_cpu(node_cpu(&c,c.start_node));
        if (g_pf_n > 0){
            fprintf(rpt, "prefetch: HW prefetchers DISABLED (MSR 0x1A4|=0x2F) on cpu(s):");
            for (int i = 0; i < g_pf_n; i++) fprintf(rpt, " %d", g_pf[i].cpu);
            fprintf(rpt, "; restored on exit\n");
        }
    }
    if (c.freq_pin){
        if (op_cpu_of(&c)>=0)             plat_cpu_freq_pin(op_cpu_of(&c));
        if (node_cpu(&c,c.start_node)>=0) plat_cpu_freq_pin(node_cpu(&c,c.start_node));
        int nok = 0; const char *khz = NULL;
        for (int i = 0; i < plat_cpu_freq_count(); i++) if (plat_cpu_freq_ok(i)){ nok++; if (!khz) khz = plat_cpu_freq_khz(i); }
        if (nok > 0){
            fprintf(rpt, "freq: core clock PINNED to %s kHz (scaling_min=scaling_max=cpuinfo_max) on cpu(s):", khz);
            for (int i = 0; i < plat_cpu_freq_count(); i++) if (plat_cpu_freq_ok(i)) fprintf(rpt, " %d", plat_cpu_freq_cpu_at(i));
            fprintf(rpt, "; restored on exit\n");
        } else if (op_cpu_of(&c)>=0 || node_cpu(&c,c.start_node)>=0){
            fprintf(rpt, "freq: pin FAILED; core clock left dynamic (check hot floor!)\n");
        }
        if (!is_dev(c.op_node) && op_cpu_of(&c)>=0
            && pin_cpu(op_cpu_of(&c))==0){
            uint64_t fl = plat_cpu_ramp();
            fprintf(rpt, "freq: op cpu%d ramped; bracket floor=%llu ns (turbo ~22, base ~44)\n",
                    op_cpu_of(&c), (unsigned long long)host_tsc_to_ns(fl));
        }
    }
    dev_ctx_t dev;
    if (dev_open(&dev,&c,rpt)!=0){ fclose(rpt); fclose(csv); return 1; }
    double med_ns=0; long nsamp=0;
    if (timed_phase(&c,&dev,nm,csv,rpt,&med_ns,&nsamp)!=0){ dev_close(&dev); fclose(csv); fclose(rpt); return 1; }
    fclose(csv);
    uint64_t wr_timed=dev_measured_writes();   /* for the --pmon-dump count line */
    printf("CASE case=%s home=%s start_node=%s start_state=%s op_node=%s op=%s tests=%d iters=%d samples=%ld median_ns=%.1f status=OK\n",
        nm,home_str(c.home),node_str(c.start_node),state_tag(c.start_state),node_str(c.op_node),op_str(c.op),
        c.tests,c.iters,nsamp,med_ns);
    fflush(stdout);
    int pmon_per=c.iters<(int)LINES_PER_PAGE?c.iters:(int)LINES_PER_PAGE;
    long samples=(long)(c.tests*pages_needed(&c))*pmon_per;
    int fd[NSOCK]={-1,-1}; int nsock=0;
    if (c.pmon_reps>0){
        if (open_msr_fd(&fd[0],(uint32_t)c.cpu_s0)==0) nsock++; else fprintf(rpt,"WARN cannot open MSR cpu_s0=%d (need root + `modprobe msr`)\n",c.cpu_s0);
        if (open_msr_fd(&fd[1],(uint32_t)c.cpu_s1)==0) nsock++; else fprintf(rpt,"WARN cannot open MSR cpu_s1=%d\n",c.cpu_s1);
    } else fprintf(rpt,"PMON skipped (--pmon-reps 0)\n");
    if (nsock>0){
        /* A device op used to be forced RAW because there was no sensible IDLE
         * baseline for it: the stock idle is a CPU spin budgeted at 200 ns/op,
         * while a device op's shutter-open time is a full MMIO round trip, so
         * the two windows differed in duration by orders of magnitude and the
         * subtraction removed nothing. --pmon-idle matched supplies the missing
         * baseline (spin for the WORK window's MEASURED duration), so a device
         * op can finally use WORK-IDLE. */
        int eff_raw = c.pmon_raw || (is_dev(c.op_node) && !c.pmon_idle_matched);
        pmon_phase(&c,&dev,fd,c.pmon_reps,eff_raw);
        pmon_report_rpt(&c,rpt,eff_raw,c.pmon_reps,samples);
        pmon_report_cha_noise(&c,rpt,c.pmon_reps);
        pmon_emit_stdout(&c,nm,c.pmon_reps,samples);
        if (c.dev_start_hint!=DSH_AUTO){
            uint32_t sn; double sns; int serr; dev_seed_stats(&sn,&sns,&serr);
            /* ds G10. `n` counts every seed op of the whole run -- the timed
             * phase and every PMON window -- because a construction that fails
             * only inside the replay would otherwise be invisible. */
            fprintf(rpt,"device start construction check: hint=%s ops=%u mean_ns=%.1f errors=%d\n",
                    dev_start_hint_str(c.dev_start_hint),sn,sns,serr);
            printf("DEVSEED case=%s hint=%s ops=%u mean_ns=%.1f errors=%d\n",
                   nm,dev_start_hint_str(c.dev_start_hint),sn,sns,serr);
            fflush(stdout);
        }
        for (int s=0;s<NSOCK;s++) if (fd[s]>=0){ pmon_freeze_all(fd[s],1); close(fd[s]); }
    } else {
        fprintf(rpt,"PMON unavailable; latency-only run\n");
        printf("PMON case=%s pmon_reps=0 replay_samples=0 snoops_sent_bcst_local=0 snoops_sent_bcst_remote=0 "
               "snoops_sent_direct_local=0 snoops_sent_direct_remote=0 dir_lookup_snp=0 dir_lookup_nosnp=0 "
               "osb_bcst=0 snoops_sent_all=0 hitme_miss=0 hitme_hit=0 snoop_resp_lnd=0 dir_update=0 "
               "req_rd_local=0 req_rd_remote=0 req_wr_local=0 req_wr_remote=0 m2m_rd=0 m2m_wr=0 "
               "imc_cas_rd=0 imc_cas_wr=0 imc_cas_rd_uf=0 top_socket=-1 top_cha=-1 top_cha_net=0\n",nm);
        fflush(stdout);
    }
    uint64_t wr_pmon=dev_measured_writes();
    if (cell_uses_device(&c) && dev.opened) clst_phase(&c,&dev,nm,rpt);
    else printf("CLST case=%s h2d=0 control=0 td0=0 td1=0 th0=0 th1=0\n",nm);   /* pure-host: no CLST signal */
    fflush(stdout);
    if (c.pmon_dump){
        /* The writes that carried --wstrb, per phase. The port-1 partial-beat
         * counter (TGEN_PW_PBEATS) must move by exactly `total` for a partial
         * mask and by 0 for full64; a runner reads it around the process
         * (llc_breakdown_counters ds 2026-09-11 §12.3). */
        uint64_t wr_all=dev_measured_writes();
        fprintf(rpt,"device measured writes: timed=%llu pmon=%llu clst=%llu total=%llu\n",
                (unsigned long long)wr_timed,(unsigned long long)(wr_pmon-wr_timed),
                (unsigned long long)(wr_all-wr_pmon),(unsigned long long)wr_all);
    }
    dev_close(&dev);
    fprintf(rpt,"DONE\n"); fclose(rpt); return 0;
}
