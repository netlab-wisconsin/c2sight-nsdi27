/*
 * report.c — cacheline_state_latency: everything that is written out.
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * OWNS: the output directory (mkdir_p), the human result.rpt PMON tables, the
 * single-CHA noise check, and pmon_emit_stdout -- the one machine-readable
 * PMON line the Python sweeper parses.
 *
 * EVERY BYTE HERE IS AN INTERFACE. python/experiments/cacheline_latency/
 * cacheline_state_lat_sweep.py regex-parses the stdout lines and the figure
 * names, so a changed format string, key order or separator breaks a sweep
 * silently rather than loudly. stat_fmt's "mean[min,max]" has no internal
 * space on purpose: it must survive whitespace tokenization.
 *
 * DOES NOT OWN: latencies.csv, which timed_phase writes in host_arm.c, nor the
 * trace / phases / host_win CSVs, which clst_phase writes in device_arm.c --
 * both stay next to the data they emit. It computes nothing: every number
 * comes from the g_* accumulators pmon_figs.c filled.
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
#include "platform/plat_log.h"
#include "device/traffic_generator.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "device/clst_mon.h"
#include "device/avmm.h"
#include "device/clst_monitor_host.h"   /* clst_global_read_timer + CLST_OFF_GLOBAL_TIMER (host-window stamp) */

#include "csl_internal.h"

int mkdir_p(const char *path) {
    char tmp[1024];
    size_t n = snprintf(tmp, sizeof(tmp), "%s", path);
    for (size_t i = 1; i < n; i++)
        if (tmp[i] == '/') { tmp[i] = 0; mkdir(tmp, 0755); tmp[i] = '/'; }
    if (mkdir(path, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

const char *XTRA_NAME[NXTRA]={"m2m_rd","m2m_wr","imc_cas_rd","imc_cas_wr","imc_cas_rd_uf"};

/* Human report: S0 | S1 | both, mean[min,max] of WORK-IDLE net. Without --full
 * only passes B+C (the spec's 8 figures) are tabulated; --full adds A+D. */
void pmon_report_rpt(const cfg_t*c,FILE*rpt,int raw,int reps,long samples){
    char b0[40],b1[40],bb[40];
    /* the count of passes actually TABULATED below, not NPASS: without --full
     * PASS_A and PASS_D are skipped, and a banner that says 18 over a 16-row
     * table is a small lie the next reader has to debug. */
    int npass_shown = c->full ? NPASS : NPASS - 2;
    fprintf(rpt,"\n==== CHA PMON (%d of %d passes, measure-only; net=%s; mean[min,max] over %d reps; samples=%ld/window) ====\n",
            npass_shown, NPASS, raw?"RAW totals (WORK only)":"WORK-IDLE (IDLE=same start state, op omitted)", reps, samples);
    fprintf(rpt,"  %-26s %-22s %-22s %-22s\n","figure","S0","S1","both");
    for (int pass=0;pass<NPASS;pass++){
        if (!c->full && (pass==PASS_A || pass==PASS_D)) continue;
        for (int e=0;e<g_passes[pass].n;e++){
            const stat_t*st=g_net[pass][e];
            fprintf(rpt,"  %-26s %-22s %-22s %-22s\n",g_passes[pass].ev[e].name,
                    stat_fmt(&st[0],b0,sizeof(b0)),stat_fmt(&st[1],b1,sizeof(b1)),stat_fmt(&st[2],bb,sizeof(bb)));
        }
    }
    {   static const char *xdesc[NXTRA]={
            "M2M IMC_READS (socket DRAM read requests)",
            "M2M IMC_WRITES (socket DRAM write requests)",
            "iMC CAS_COUNT.RD (column reads incl. underfill/RMW + scrub)",
            "iMC CAS_COUNT.WR (column writes)",
            "iMC CAS_COUNT.RD_UNDERFILL (RMW read halves of partial writes)"};
        for (int x=0;x<NXTRA;x++)
            fprintf(rpt,"  %-26s %-22s %-22s %-22s  <- %s\n",XTRA_NAME[x],
                    stat_fmt(&g_xtra_net[x][0],b0,sizeof(b0)),
                    stat_fmt(&g_xtra_net[x][1],b1,sizeof(b1)),
                    stat_fmt(&g_xtra_net[x][2],bb,sizeof(bb)),xdesc[x]);
    }
    int hs=(stat_mean(&g_spike[1])>stat_mean(&g_spike[0]))?1:0;
    fprintf(rpt,"  home CHA (snoops_sent_all spike): S%d CHA%d = %s\n",hs,g_spike_cha[hs],stat_fmt(&g_spike[hs],b0,sizeof(b0)));
    double resp = stat_mean(&g_net[PASS_C][2][2]);   /* snoop_resp_lnd both  */
    double hh   = stat_mean(&g_net[PASS_C][1][2]);    /* hitme_hit            */
    double du   = stat_mean(&g_net[PASS_C][3][2]);    /* dir_update           */
    double rrem = stat_mean(&g_net[PASS_D][1][2]) + stat_mean(&g_net[PASS_D][3][2]); /* req_*_remote */
    fprintf(rpt,"  interp: snoop_resp_lnd=%.1f (snoops that LANDED on a remote owner -> cross-socket\n"
                "          ownership transfer, the dominant latency driver); dir maintenance\n"
                "          hitme_hit+dir_update=%.1f (host keeping fine ownership state); request-in\n"
                "          remote=%.1f (op crossed sockets). directed/broadcast split is degenerate\n"
                "          on a 2-socket part (oq3) -- read req_*_remote + snoop_resp_lnd instead.\n",
                resp, hh+du, rrem);
}

/* Single-CHA noise check: per figure, compare the all-CHA sum (what the tool
 * reports today) against the single hottest CHA on its home socket. Prints mean,
 * run-to-run stddev, [min,max], and the noise ratio std(sum)/std(top1). Thesis:
 * summing ~34 CHAs piles up ~sqrt(34)x more ambient noise than reading the one
 * home CHA, so ratio>1 when ambient dominates; for a single-line corner the top1
 * CHA also keeps (almost) all the signal, so its SNR is far better. */
void pmon_report_cha_noise(const cfg_t*c,FILE*rpt,int reps){
    int calib=c->pmon_cha_calib;
    /* Home CHA: prefer the PA->CHA HASH localization (hammer, set in pmon_phase);
     * fall back to voting across figures on the home socket if the hammer found no
     * clear winner (e.g. HDM). The line maps to ONE home CHA where all its counters
     * land, so reading that fixed CHA every rep has no per-rep-argmax noise bias. */
    int home_s=(c->home==LOC_S0)?0:1, home_c=-1;
    const char *calib_src="none";
    if (calib){
        if (g_home_cha>=0){ home_s=g_home_sock; home_c=g_home_cha; calib_src="PA-hash(hammer)"; }
        else {
            double best=-1.0;
            for (int i=0;i<NUM_CHA;i++){
                double sc=0.0;
                for (int pass=0;pass<NPASS;pass++)
                    for (int e=0;e<g_passes[pass].n;e++)
                        sc+=stat_mean(&g_cha[pass][e][home_s][i]);
                if (sc>best){ best=sc; home_c=i; }
            }
            calib_src="vote(fallback)";
        }
    }
    fprintf(rpt,"\n==== single-CHA noise check (all-CHA sum vs single hottest CHA%s; mean s=stddev[min,max] over %d reps) ====\n",
            calib?" vs calibrated fixed home CHA":"", reps);
    if (calib){
        /* PA->CHA hash maps the line to ONE index k; the SAME index exists on BOTH
         * sockets (T7: "S0 and S1 share one hash"). So read CHA[k] on each socket:
         * S0=home directory/snoops/rrq for an S0-homed line, S1=the requester-side
         * agent (the S1 core's tor_ia miss), and vice-versa. */
        fprintf(rpt,"  calibrated home CHA index [%s]: C%d  (home socket S%d; read on BOTH sockets; "
                "calib cols = %d%%-trimmed mean[p%d,p%d] over %d reps%s)\n",
                calib_src,home_c,home_s,c->pmon_trim,c->pmon_trim,100-c->pmon_trim,reps,
                (c->cha_bucket>0 && g_bucket_n>0) ? "; per-op = (N-summed)/N" : "");
        if (c->cha_bucket>0 && g_bucket_n>0){
            fprintf(rpt,"  cha-bucket: N=%d lines on the home CHA per window\n",g_bucket_n);
            /* The bucket's PAs, one per line, so a reducer can re-derive each
             * line's CHA from the validated PA->CHA hash table
             * (doc/opened_issues/cha_hash_verify/) instead of trusting the
             * hammer that selected them. This is the ds 2026-09-03 §5 G5 gate:
             * without it "--cha-pin 15" is a label, not a checked fact. */
            for (int i=0;i<g_bucket_n;i++)
                fprintf(rpt,"  bucket_pa[%02d] = 0x%012llx\n",i,(unsigned long long)bucket_pa_at(i));
        }
        fprintf(rpt,"  %-22s %-26s %-28s %-24s %-24s %-11s %s\n","figure","sum_all_CHA(both)",
                "top1_CHA(per-rep max)","calib_S0(idx)","calib_S1(idx)","ratio_top1","ratio_calib");
    } else
        fprintf(rpt,"  %-22s %-26s %-28s %s\n","figure","sum_all_CHA(both)","top1_CHA(home sock)","std_ratio");
    for (int pass=0;pass<NPASS;pass++){
        if (!c->full && (pass==PASS_A || pass==PASS_D)) continue;
        for (int e=0;e<g_passes[pass].n;e++){
            const stat_t*ssum=&g_net[pass][e][2];
            int hs=(stat_mean(&g_top[pass][e][1])>stat_mean(&g_top[pass][e][0]))?1:0;
            const stat_t*stop=&g_top[pass][e][hs];
            double sd_sum=stat_std(ssum), sd_top=stat_std(stop);
            double ratio=sd_top>1e-9?sd_sum/sd_top:(sd_sum>1e-9?999.0:1.0);
            char a[48],b[56];
            snprintf(a,sizeof(a),"%.1f s%.2f[%lu,%lu]",stat_mean(ssum),sd_sum,(unsigned long)ssum->mn,(unsigned long)ssum->mx);
            snprintf(b,sizeof(b),"S%dC%d %.1f s%.2f[%lu,%lu]",hs,g_top_cha[pass][e][hs],stat_mean(stop),sd_top,(unsigned long)stop->mn,(unsigned long)stop->mx);
            if (calib){
                /* read the calibrated index k on BOTH sockets, fixed across figures.
                 * For the hammer index we have per-rep values -> report TRIMMED
                 * mean[p10,p90] (long-tail-robust); else fall back to mean[min,max]. */
                char d0[40],d1[40];
                if (home_c>=0){
                    const stat_t*c0=&g_cha[pass][e][0][home_c];
                    const stat_t*c1=&g_cha[pass][e][1][home_c];
                    double m0,lo0,hi0,m1,lo1,hi1;
                    if (home_c==g_home_cha){
                        trim_stats(g_home_net[pass][e][0],reps,c->pmon_trim,&m0,&lo0,&hi0);
                        trim_stats(g_home_net[pass][e][1],reps,c->pmon_trim,&m1,&lo1,&hi1);
                    } else {
                        m0=stat_mean(c0); lo0=(double)c0->mn; hi0=(double)c0->mx;
                        m1=stat_mean(c1); lo1=(double)c1->mn; hi1=(double)c1->mx;
                    }
                    /* show the TRIMMED mean over [p_lo,p_hi] and that range; with a
                     * CHA bucket the home CHA holds ~N*per-op, so divide everything by N
                     * to report per-op (values then fractional -> float format). */
                    double D=(c->cha_bucket>0 && g_bucket_n>0)?(double)g_bucket_n:1.0;
                    snprintf(d0,sizeof(d0),"C%d %.2f s%.2f[%.2f,%.2f]",home_c,m0/D,stat_std(c0)/D,lo0/D,hi0/D);
                    snprintf(d1,sizeof(d1),"C%d %.2f s%.2f[%.2f,%.2f]",home_c,m1/D,stat_std(c1)/D,lo1/D,hi1/D);
                    const stat_t*ch=&g_cha[pass][e][home_s][home_c];   /* ratio vs the home socket's CHA[k] */
                    double sd_cal=stat_std(ch);
                    double ratio_c=sd_cal>1e-9?sd_sum/sd_cal:(sd_sum>1e-9?999.0:1.0);
                    fprintf(rpt,"  %-22s %-26s %-28s %-24s %-24s %-11.2f %.2f\n",g_passes[pass].ev[e].name,a,b,d0,d1,ratio,ratio_c);
                } else {
                    fprintf(rpt,"  %-22s %-26s %-28s %-24s %-24s %-11.2f %.2f\n",g_passes[pass].ev[e].name,a,b,"-","-",ratio,1.0);
                }
            } else {
                fprintf(rpt,"  %-22s %-26s %-28s %.2f\n",g_passes[pass].ev[e].name,a,b,ratio);
            }
        }
    }
}

/* One machine-readable line for the Python sweep: both-socket MEAN net per
 * figure, fixed key order matching the pass tables, plus the home CHA. */
void pmon_emit_stdout(const cfg_t*c,const char*nm,int reps,long samples){
    (void)c;
    int hs=(stat_mean(&g_spike[1])>stat_mean(&g_spike[0]))?1:0;
    printf("PMON case=%s pmon_reps=%d replay_samples=%ld",nm,reps,samples);
    /* per figure: <name>=both <name>_s0=S0-CHAs <name>_s1=S1-CHAs. The _s0/_s1
     * split marks which socket's CHAs the counts came from (g_net [0]=S0 [1]=S1
     * [2]=both); 'both' stays first for backward compat with older parsers.
     * Each value is "mean[min,max]" over the pmon_reps windows (stat_fmt has no
     * internal spaces, so it survives whitespace tokenization by the parser). */
    for (int pass=0;pass<NPASS;pass++)
        for (int e=0;e<g_passes[pass].n;e++){
            const char*en=g_passes[pass].ev[e].name;
            char bb[40],b0[40],b1[40];
            printf(" %s=%s %s_s0=%s %s_s1=%s",
                   en, stat_fmt(&g_net[pass][e][2],bb,sizeof(bb)),
                   en, stat_fmt(&g_net[pass][e][0],b0,sizeof(b0)),
                   en, stat_fmt(&g_net[pass][e][1],b1,sizeof(b1)));
        }
    {   /* M2M DRAM-read count: same "figure" grammar so the sweeper parses it
         * like any CHA fig (socket-global — semantics match the old_s0/old_s1
         * batch columns, not the calibrated single-CHA ones). */
        char bb[40],b0[40],b1[40];
        for (int x=0;x<NXTRA;x++)
            printf(" %s=%s %s_s0=%s %s_s1=%s",
                   XTRA_NAME[x], stat_fmt(&g_xtra_net[x][2],bb,sizeof(bb)),
                   XTRA_NAME[x], stat_fmt(&g_xtra_net[x][0],b0,sizeof(b0)),
                   XTRA_NAME[x], stat_fmt(&g_xtra_net[x][1],b1,sizeof(b1)));
    }
    printf(" top_socket=%d top_cha=%d top_cha_net=%.1f\n",hs,g_spike_cha[hs],stat_mean(&g_spike[hs]));
    fflush(stdout);
}
