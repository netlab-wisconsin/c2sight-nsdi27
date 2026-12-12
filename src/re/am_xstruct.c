/* src/re/am_xstruct.c — see am_xstruct.h. Pure arithmetic, no I/O. */
#include "am_xstruct.h"

#define AM_XS_MAX 4096

int am_xs_pool_need(int m_max, int n_max)
{
    if (m_max < 1 || n_max < 0) return 0;
    if (m_max > AM_XS_MAX || n_max > AM_XS_MAX) return 0;
    return m_max + n_max;
}

int am_xs_probe_idx(int rep, int m)
{
    if (m < 1 || rep < 0) return -1;
    return rep % m;
}

double am_xs_cross(const int *n, const double *drop, int k, double level)
{
    if (!n || !drop || k < 1) return -1.0;
    if (drop[0] >= level) return (double)n[0];
    for (int i = 1; i < k; i++) {
        if (drop[i] < level) continue;
        double dy = drop[i] - drop[i - 1];
        double dx = (double)(n[i] - n[i - 1]);
        /* A vertical step (two rungs at the same n, or a zero-width rise)
         * crosses AT the upper rung; dividing by dy == 0 would produce an
         * infinity that reads downstream as a way count. */
        if (dy <= 0.0 || dx <= 0.0) return (double)n[i];
        return (double)n[i - 1] + dx * (level - drop[i - 1]) / dy;
    }
    return -1.0;
}

double am_xs_wdir(double n_star, int m)
{
    if (n_star < 0.0 || m < 1) return -1.0;
    return n_star - 1.0 + (double)m;
}
