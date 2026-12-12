/**
 * File: src/experiments/imc_pa_mapping/ipm_topo.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Phase A's read-only census and the box_map_gate -- see ipm_topo.h.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ipm_topo.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>

/* ------------------------------------------------------------------ sysfs -- */

static int slurp(const char *path, char *buf, size_t n)
{
    FILE *f = fopen(path, "r");
    if (!f) { if (n) buf[0] = 0; return -1; }
    size_t got = fread(buf, 1, n - 1, f);
    fclose(f);
    buf[got] = 0;
    while (got && (buf[got - 1] == '\n' || buf[got - 1] == ' ')) buf[--got] = 0;
    return 0;
}

static int slurp_int(const char *path, int *out)
{
    char b[64];
    if (slurp(path, b, sizeof(b)) != 0) return -1;
    char *end = NULL;
    long v = strtol(b, &end, 0);
    if (end == b) return -1;
    *out = (int)v;
    return 0;
}

static int cpu_pkg_of(int cpu)
{
    char p[160];
    snprintf(p, sizeof(p),
             "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
    int v = -1;
    if (slurp_int(p, &v) != 0) return -1;
    return v;
}

/* "0,32" / "0-31" -> mark every package that list touches. */
static void mark_sockets(const char *mask, int *on_sock)
{
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s", mask);
    for (char *tok = strtok(tmp, ",\n"); tok; tok = strtok(NULL, ",\n")) {
        int a = 0, b = 0;
        if (sscanf(tok, "%d-%d", &a, &b) == 2) {
            for (int c = a; c <= b; c++) {
                int s = cpu_pkg_of(c);
                if (s >= 0 && s < IPM_MAX_SOCK) on_sock[s] = 1;
            }
        } else if (sscanf(tok, "%d", &a) == 1) {
            int s = cpu_pkg_of(a);
            if (s >= 0 && s < IPM_MAX_SOCK) on_sock[s] = 1;
        }
    }
}

static void read_pmu_group(const char *pmu, ipm_pmu_box_t *box, int max, int *n)
{
    *n = 0;
    for (int i = 0; i < max; i++) {
        char p[192];
        snprintf(p, sizeof(p), "/sys/bus/event_source/devices/%s_%d/type", pmu, i);
        int type = 0;
        if (slurp_int(p, &type) != 0) break;
        box[i].present = 1;
        box[i].type = type;
        snprintf(p, sizeof(p), "/sys/bus/event_source/devices/%s_%d/cpumask", pmu, i);
        slurp(p, box[i].cpumask, sizeof(box[i].cpumask));
        mark_sockets(box[i].cpumask, box[i].on_sock);
        *n = i + 1;
    }
}

/* mc_name looks like "Intel_10nm Socket#1 IMC#2". */
static void parse_mc_name(const char *s, int *sock, int *imc)
{
    *sock = -1; *imc = -1;
    const char *p = strstr(s, "Socket#");
    if (p) *sock = atoi(p + 7);
    p = strstr(s, "IMC#");
    if (p) *imc = atoi(p + 4);
}

static void read_edac(ipm_topo_t *t)
{
    for (int i = 0; i < IPM_MAX_MC * IPM_MAX_SOCK; i++) {
        char d[128];
        snprintf(d, sizeof(d), "/sys/devices/system/edac/mc/mc%d", i);
        char p[512], nm[128];
        snprintf(p, sizeof(p), "%s/mc_name", d);
        if (slurp(p, nm, sizeof(nm)) != 0) break;

        ipm_edac_mc_t *m = &t->mc[i];
        m->present = 1;
        parse_mc_name(nm, &m->sock, &m->imc_num);
        char sz[64];
        snprintf(p, sizeof(p), "%s/size_mb", d);
        m->size_mb = (slurp(p, sz, sizeof(sz)) == 0) ? strtol(sz, NULL, 10) : 0;
        m->chan_max = -1;

        /* Populated channels: one dimm* directory per populated slot; the
         * channel number lives in the label, "..._Chan#0_DIMM#0". */
        int seen[32] = { 0 };
        DIR *dp = opendir(d);
        if (dp) {
            struct dirent *de;
            while ((de = readdir(dp))) {
                if (strncmp(de->d_name, "dimm", 4) != 0) continue;
                char lab[160];
                snprintf(p, sizeof(p), "%s/%s/dimm_label", d, de->d_name);
                if (slurp(p, lab, sizeof(lab)) != 0) continue;
                const char *c = strstr(lab, "Chan#");
                int ch = c ? atoi(c + 5) : -1;
                if (ch >= 0 && ch < 32 && !seen[ch]) {
                    seen[ch] = 1;
                    m->nchan_pop++;
                    if (ch > m->chan_max) m->chan_max = ch;
                }
            }
            closedir(dp);
        }
        t->n_mc = i + 1;
        if (m->sock >= 0 && m->sock < IPM_MAX_SOCK) {
            t->mc_per_sock[m->sock]++;
            if (m->chan_max > t->chan_max_sock[m->sock])
                t->chan_max_sock[m->sock] = m->chan_max;
        }
    }
}

static void read_numa(ipm_topo_t *t)
{
    for (int i = 0; i < 8; i++) t->node_sock[i] = -1;
    for (int n = 0; n < 8; n++) {
        char p[160], cl[512];
        snprintf(p, sizeof(p), "/sys/devices/system/node/node%d/cpulist", n);
        if (slurp(p, cl, sizeof(cl)) != 0) break;
        t->nnode = n + 1;
        if (!cl[0]) continue;                     /* memory-only node (HDM) */
        int first = atoi(cl);
        t->node_sock[n] = cpu_pkg_of(first);
    }
    int maxs = -1, per[IPM_MAX_SOCK] = { 0 };
    for (int n = 0; n < t->nnode && n < 8; n++) {
        int s = t->node_sock[n];
        if (s < 0 || s >= IPM_MAX_SOCK) continue;
        per[s]++;
        if (s > maxs) maxs = s;
    }
    t->nsock = maxs + 1;
    t->nodes_per_sock = (t->nsock > 0) ? per[0] : 0;
    for (int s = 1; s < t->nsock; s++)
        if (per[s] != t->nodes_per_sock) t->nodes_per_sock = -1;  /* asymmetric */
    /* SNC is not directly readable. More than one CPU-bearing NUMA node per
     * package is what it looks like from here; one node per package is what
     * SNC-off looks like. Anything else is left unknown rather than guessed. */
    if (t->nodes_per_sock == 1)      snprintf(t->snc_mode, sizeof(t->snc_mode), "off");
    else if (t->nodes_per_sock > 1)  snprintf(t->snc_mode, sizeof(t->snc_mode), "on_x%d", t->nodes_per_sock);
    else                             snprintf(t->snc_mode, sizeof(t->snc_mode), "unknown");
}

int ipm_topo_read(ipm_topo_t *t)
{
    if (!t) return -1;
    memset(t, 0, sizeof(*t));
    for (int s = 0; s < IPM_MAX_SOCK; s++) t->chan_max_sock[s] = -1;

    read_pmu_group("uncore_imc", t->imc, IPM_MAX_BOX, &t->n_imc_box);
    read_pmu_group("uncore_m2m", t->m2m, IPM_MAX_M2M, &t->n_m2m_box);
    if (t->n_imc_box == 0) return -1;

    read_edac(t);
    read_numa(t);

    slurp("/proc/sys/kernel/random/boot_id", t->boot_id, sizeof(t->boot_id));
    struct utsname u;
    if (uname(&u) == 0) snprintf(t->kernel, sizeof(t->kernel), "%s", u.release);

    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "model name", 10) == 0) {
                char *c = strchr(line, ':');
                if (c) {
                    c++;
                    while (*c == ' ') c++;
                    snprintf(t->cpu_model, sizeof(t->cpu_model), "%s", c);
                    size_t L = strlen(t->cpu_model);
                    while (L && t->cpu_model[L - 1] == '\n') t->cpu_model[--L] = 0;
                }
                break;
            }
        }
        fclose(f);
    }
    return 0;
}

void ipm_topo_dump(const ipm_topo_t *t, FILE *f)
{
    if (!t || !f) return;
    fprintf(f, "# machine\n");
    fprintf(f, "cpu_model       %s\n", t->cpu_model);
    fprintf(f, "kernel          %s\n", t->kernel);
    fprintf(f, "boot_id         %s\n", t->boot_id);
    fprintf(f, "sockets         %d\n", t->nsock);
    fprintf(f, "numa_nodes      %d\n", t->nnode);
    fprintf(f, "nodes_per_sock  %d\n", t->nodes_per_sock);
    fprintf(f, "snc_mode        %s\n", t->snc_mode);
    for (int n = 0; n < t->nnode && n < 8; n++)
        fprintf(f, "node%-2d sock     %d\n", n, t->node_sock[n]);

    fprintf(f, "# uncore_imc PMU boxes\n");
    for (int i = 0; i < t->n_imc_box; i++)
        fprintf(f, "uncore_imc_%-2d   type=%d cpumask=%s sock0=%d sock1=%d\n",
                i, t->imc[i].type, t->imc[i].cpumask,
                t->imc[i].on_sock[0], t->imc[i].on_sock[1]);
    fprintf(f, "# uncore_m2m PMU boxes\n");
    for (int i = 0; i < t->n_m2m_box; i++)
        fprintf(f, "uncore_m2m_%-2d   type=%d cpumask=%s sock0=%d sock1=%d\n",
                i, t->m2m[i].type, t->m2m[i].cpumask,
                t->m2m[i].on_sock[0], t->m2m[i].on_sock[1]);

    fprintf(f, "# EDAC controllers\n");
    for (int i = 0; i < t->n_mc; i++) {
        if (!t->mc[i].present) continue;
        fprintf(f, "mc%-2d            sock=%d imc_num=%d size_mb=%ld "
                   "chan_populated=%d chan_max=%d\n",
                i, t->mc[i].sock, t->mc[i].imc_num, t->mc[i].size_mb,
                t->mc[i].nchan_pop, t->mc[i].chan_max);
    }
    for (int s = 0; s < t->nsock && s < IPM_MAX_SOCK; s++)
        fprintf(f, "sock%d           controllers=%d chan_max=%d\n",
                s, t->mc_per_sock[s], t->chan_max_sock[s]);
}

/* -------------------------------------------------------- box_map_gate ----- */

int ipm_boxmap_decide(ipm_boxmap_t *bm, const ipm_topo_t *t, int sock)
{
    if (!bm || !t) return -1;
    bm->passed = 0;
    for (int b = 0; b < IPM_MAX_BOX; b++) { bm->imc_id[b] = -1; bm->channel_id[b] = -1; }
    if (sock < 0 || sock >= IPM_MAX_SOCK) {
        snprintf(bm->why, sizeof(bm->why), "socket %d out of range", sock);
        return -1;
    }

    int n_mc    = t->mc_per_sock[sock];
    int chan_hi = t->chan_max_sock[sock];
    if (n_mc <= 0 || chan_hi < 0) {
        snprintf(bm->why, sizeof(bm->why),
                 "E1: EDAC gave no controller/channel population for socket %d", sock);
        return -1;
    }
    int expect_active = n_mc * (chan_hi + 1);

    int nact = 0;
    for (int b = 0; b < bm->nbox; b++) if (bm->active[b]) nact++;
    if (nact != expect_active) {
        snprintf(bm->why, sizeof(bm->why),
                 "E1: %d active imc_box but EDAC says %d controllers x %d channels = %d",
                 nact, n_mc, chan_hi + 1, expect_active);
        return -1;
    }

    /* E2: every active box names an M2M box; group the active boxes by it. */
    int grp_m2m[IPM_MAX_M2M], grp_n[IPM_MAX_M2M], ngrp = 0;
    for (int i = 0; i < IPM_MAX_M2M; i++) { grp_m2m[i] = -1; grp_n[i] = 0; }

    for (int b = 0; b < bm->nbox; b++) {
        if (!bm->active[b]) continue;
        int m = bm->m2m_of[b];
        if (m < 0) {
            snprintf(bm->why, sizeof(bm->why),
                     "E2: active imc_box %d never paired with an M2M box",
                     bm->box_id[b]);
            return -1;
        }
        int g = -1;
        for (int i = 0; i < ngrp; i++) if (grp_m2m[i] == m) { g = i; break; }
        if (g < 0) {
            if (ngrp >= IPM_MAX_M2M) {
                snprintf(bm->why, sizeof(bm->why), "E2: more M2M groups than boxes");
                return -1;
            }
            g = ngrp++;
            grp_m2m[g] = m;
        }
        bm->channel_id[b] = grp_n[g]++;      /* rank within its controller */
        bm->imc_id[b] = m;
    }

    if (ngrp != n_mc) {
        snprintf(bm->why, sizeof(bm->why),
                 "E2: %d distinct M2M boxes but EDAC says %d controllers", ngrp, n_mc);
        goto fail;
    }
    for (int i = 0; i < ngrp; i++)
        if (grp_n[i] != chan_hi + 1) {
            snprintf(bm->why, sizeof(bm->why),
                     "E2: M2M box %d carries %d active channels, EDAC says %d",
                     grp_m2m[i], grp_n[i], chan_hi + 1);
            goto fail;
        }

    bm->passed = 1;
    snprintf(bm->why, sizeof(bm->why),
             "E1 %d active boxes == %d controllers x %d channels; "
             "E2 pairs onto %d distinct M2M boxes",
             nact, n_mc, chan_hi + 1, ngrp);
    return 0;

fail:
    for (int b = 0; b < IPM_MAX_BOX; b++) { bm->imc_id[b] = -1; bm->channel_id[b] = -1; }
    return -1;
}
