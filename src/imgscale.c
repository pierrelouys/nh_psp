#include "imgscale.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define ONE 16384

typedef struct { int *start, *count; int16_t *w; size_t *off; } Axis;

static void axis_free(Axis *a) { free(a->start); free(a->count); free(a->w); free(a->off); memset(a, 0, sizeof(*a)); }

static double sinc(double x) {
    if (x > -1e-9 && x < 1e-9) return 1.0;
    x *= 3.14159265358979323846;
    return sin(x) / x;
}
static double lanczos3(double x) {
    x = fabs(x);
    return x >= 3.0 ? 0.0 : sinc(x) * sinc(x / 3.0);
}

static int axis_build(Axis *a, int src, int dst) {
    double scale = (double)src / dst, fs = scale > 1.0 ? scale : 1.0, radius = 3.0 * fs;
    size_t total = 0, o = 0;
    int d, j;
    memset(a, 0, sizeof(*a));
    a->start = malloc(sizeof(int) * dst);
    a->count = malloc(sizeof(int) * dst);
    a->off = malloc(sizeof(size_t) * dst);
    if (!a->start || !a->count || !a->off) goto fail;
    for (d = 0; d < dst; ++d) {
        double c = (d + 0.5) * scale - 0.5;
        int first = (int)ceil(c - radius), last = (int)floor(c + radius);
        if (first < 0) first = 0;
        if (last >= src) last = src - 1;
        if (last < first) first = last = (int)(c + 0.5) < 0 ? 0 : ((int)(c + 0.5) >= src ? src - 1 : (int)(c + 0.5));
        a->start[d] = first; a->count[d] = last - first + 1; a->off[d] = total; total += a->count[d];
    }
    a->w = malloc(sizeof(int16_t) * total);
    if (!a->w) goto fail;
    for (d = 0; d < dst; ++d) {
        double c = (d + 0.5) * scale - 0.5, sum = 0;
        int isum = 0, best = 0;
        double bd = 1e30;
        for (j = 0; j < a->count[d]; ++j) {
            double x = a->start[d] + j - c;
            sum += lanczos3(x / fs);
            if (fabs(x) < bd) { bd = fabs(x); best = j; }
        }
        for (j = 0; j < a->count[d]; ++j) {
            double wv = fabs(sum) < 1e-12 ? (j == best) : lanczos3((a->start[d] + j - c) / fs) / sum;
            long q = lround(wv * ONE);
            a->w[a->off[d] + j] = (int16_t)q;
            isum += (int)q;
        }
        a->w[a->off[d] + best] = (int16_t)(a->w[a->off[d] + best] + (ONE - isum));
    }
    (void)o;
    return 1;
fail:
    axis_free(a);
    return 0;
}

static int box(const uint8_t *src, int ss, int sw, int sh, uint8_t *dst, int ds, int dw, int dh) {
    uint32_t *acc = malloc(sizeof(uint32_t) * sw);
    int *xb = malloc(sizeof(int) * (dw + 1));
    int dy, dx, x;
    if (!acc || !xb) { free(acc); free(xb); return 0; }
    for (dx = 0; dx <= dw; ++dx) xb[dx] = (int)((long long)dx * sw / dw);
    for (dy = 0; dy < dh; ++dy) {
        int y0 = (int)((long long)dy * sh / dh), y1 = (int)((long long)(dy + 1) * sh / dh), y;
        if (y1 <= y0) y1 = y0 + 1;
        memset(acc, 0, sizeof(uint32_t) * sw);
        for (y = y0; y < y1; ++y) {
            const uint8_t *r = src + (size_t)y * ss;
            for (x = 0; x < sw; ++x) acc[x] += r[x];
        }
        for (dx = 0; dx < dw; ++dx) {
            int x0 = xb[dx], x1 = xb[dx + 1];
            uint32_t sum = 0, n, rc, v;
            if (x1 <= x0) x1 = x0 + 1;
            for (x = x0; x < x1; ++x) sum += acc[x];
            n = (uint32_t)(x1 - x0) * (uint32_t)(y1 - y0);
            rc = (65536u + n / 2) / n;
            v = (sum * rc + 32768u) >> 16;
            dst[(size_t)dy * ds + dx] = (uint8_t)(v > 255 ? 255 : v);
        }
    }
    free(acc); free(xb);
    return 1;
}

static int lanczos(const uint8_t *src, int ss, int sw, int sh, uint8_t *dst, int ds, int dw, int dh) {
    Axis ax, ay;
    int32_t *acc;
    uint16_t *row;
    int dy, dx, j, x;
    if (!axis_build(&ax, sw, dw)) return 0;
    if (!axis_build(&ay, sh, dh)) { axis_free(&ax); return 0; }
    acc = malloc(sizeof(int32_t) * sw);
    row = malloc(sizeof(uint16_t) * sw);
    if (!acc || !row) { free(acc); free(row); axis_free(&ax); axis_free(&ay); return 0; }
    for (dy = 0; dy < dh; ++dy) {
        const int16_t *wy = ay.w + ay.off[dy];
        int cnt = ay.count[dy];
        {   /* vertical: first tap initialises, others accumulate */
            const uint8_t *r = src + (size_t)ay.start[dy] * ss;
            int w0 = wy[0];
            for (x = 0; x < sw; ++x) acc[x] = r[x] * w0;
            for (j = 1; j < cnt; ++j) {
                int wj = wy[j];
                r = src + (size_t)(ay.start[dy] + j) * ss;
                for (x = 0; x < sw; ++x) acc[x] += r[x] * wj;
            }
        }
        for (x = 0; x < sw; ++x) {          /* -> Q6, clamp to [0, 255*64] */
            int32_t v = (acc[x] + 128) >> 8;
            row[x] = (uint16_t)(v < 0 ? 0 : v > 16320 ? 16320 : v);
        }
        for (dx = 0; dx < dw; ++dx) {
            const int16_t *wx = ax.w + ax.off[dx];
            const uint16_t *p = row + ax.start[dx];
            int c = ax.count[dx], k;
            int32_t s = 0;
            for (k = 0; k < c; ++k) s += p[k] * wx[k];
            s = (s + (1 << 19)) >> 20;
            dst[(size_t)dy * ds + dx] = (uint8_t)(s < 0 ? 0 : s > 255 ? 255 : s);
        }
    }
    free(acc); free(row); axis_free(&ax); axis_free(&ay);
    return 1;
}

int imgscale_plane(const uint8_t *src, int ss, int sw, int sh, uint8_t *dst, int ds, int dw, int dh, int mode) {
    if (sw == dw && sh == dh) {
        int y;
        for (y = 0; y < sh; ++y) memcpy(dst + (size_t)y * ds, src + (size_t)y * ss, sw);
        return 1;
    }
    if (mode == IMGSCALE_AUTO)
        mode = (sw >= 3 * dw && sh >= 3 * dh) ? IMGSCALE_BOX : IMGSCALE_LANCZOS;
    if (mode == IMGSCALE_BOX && (dw > sw || dh > sh)) mode = IMGSCALE_LANCZOS;
    return mode == IMGSCALE_BOX ? box(src, ss, sw, sh, dst, ds, dw, dh)
                                : lanczos(src, ss, sw, sh, dst, ds, dw, dh);
}
