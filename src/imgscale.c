#include "imgscale.h"
#include "mebump.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define ONE 16384

typedef struct { int *start, *count; int16_t *w; size_t *off; } Axis;

static void axis_free(Axis *a, Bump *b) { bump_free(b, a->start); bump_free(b, a->count); bump_free(b, a->w); bump_free(b, a->off); memset(a, 0, sizeof(*a)); }

/* The PSP FPU is single precision only: double maths (and double sin()) runs
 * in software and cost ~2.8 s per preview in the logs. The kernel is therefore
 * tabulated once with float sinf() and looked up per tap. */
#define LUT_N 2048
static float g_lut[LUT_N + 2];
static int g_lut_ready;
static void lut_init(void) {
    int i;
    if (g_lut_ready) return;
    for (i = 0; i <= LUT_N + 1; ++i) {
        float x = 3.0f * (float)i / (float)LUT_N, v;
        if (i == 0) v = 1.0f;
        else if (x >= 3.0f) v = 0.0f;
        else {
            float a = 3.14159265f * x, b = a / 3.0f;
            v = (sinf(a) / a) * (sinf(b) / b);
        }
        g_lut[i] = v;
    }
    g_lut_ready = 1;
}
static float lanczos3(float x) {
    float f;
    int i;
    if (x < 0) x = -x;
    if (x >= 3.0f) return 0.0f;
    f = x * ((float)LUT_N / 3.0f);
    i = (int)f;
    f -= (float)i;
    return g_lut[i] + (g_lut[i + 1] - g_lut[i]) * f;
}

static int axis_build(Axis *a, int src, int dst, float extent, Bump *bp) {
    float scale = extent / (float)dst, fs = scale > 1.0f ? scale : 1.0f, radius = 3.0f * fs;
    size_t total = 0, o = 0;
    int d, j;
    memset(a, 0, sizeof(*a));
    /* bp != NULL means this may be running on the Media Engine, which must never build the table
     * itself (sinf + global writes, caches not coherent): imgscale_prepare() has to have run on the
     * main CPU and been written back to RAM. mecodec_run() checks that before any job. */
    if (!g_lut_ready) {
        if (bp) return 0;
        lut_init();
    }
    a->start = bump_alloc(bp, sizeof(int) * dst);
    a->count = bump_alloc(bp, sizeof(int) * dst);
    a->off = bump_alloc(bp, sizeof(size_t) * dst);
    if (!a->start || !a->count || !a->off) goto fail;
    for (d = 0; d < dst; ++d) {
        float c = ((float)d + 0.5f) * scale - 0.5f;
        int first = (int)ceilf(c - radius), last = (int)floorf(c + radius);
        if (first < 0) first = 0;
        if (last >= src) last = src - 1;
        if (last < first) first = last = (int)(c + 0.5) < 0 ? 0 : ((int)(c + 0.5) >= src ? src - 1 : (int)(c + 0.5));
        a->start[d] = first; a->count[d] = last - first + 1; a->off[d] = total; total += a->count[d];
    }
    a->w = bump_alloc(bp, sizeof(int16_t) * total);
    if (!a->w) goto fail;
    for (d = 0; d < dst; ++d) {
        float c = ((float)d + 0.5f) * scale - 0.5f, sum = 0;
        int isum = 0, best = 0;
        float bd = 1e30f;
        for (j = 0; j < a->count[d]; ++j) {
            float x = (float)(a->start[d] + j) - c;
            sum += lanczos3(x / fs);
            if (fabsf(x) < bd) { bd = fabsf(x); best = j; }
        }
        for (j = 0; j < a->count[d]; ++j) {
            float wv = fabsf(sum) < 1e-6f ? (float)(j == best) : lanczos3(((float)(a->start[d] + j) - c) / fs) / sum;
            long q = (long)floorf(wv * ONE + 0.5f);
            a->w[a->off[d] + j] = (int16_t)q;
            isum += (int)q;
        }
        a->w[a->off[d] + best] = (int16_t)(a->w[a->off[d] + best] + (ONE - isum));
    }
    (void)o;
    return 1;
fail:
    axis_free(a, bp);
    return 0;
}

static int box(const uint8_t *src, int ss, int sw, int sh, uint8_t *dst, int ds, int dw, int dh, float ex, float ey, Bump *bp) {
    uint32_t *acc = bump_alloc(bp, sizeof(uint32_t) * sw);
    int *xb = bump_alloc(bp, sizeof(int) * (dw + 1));
    int dy, dx, x;
    if (!acc || !xb) { bump_free(bp, acc); bump_free(bp, xb); return 0; }
    for (dx = 0; dx <= dw; ++dx) { xb[dx] = (int)((float)dx * ex / (float)dw); if (xb[dx] > sw) xb[dx] = sw; }
    for (dy = 0; dy < dh; ++dy) {
        int y0 = (int)((float)dy * ey / (float)dh), y1 = (int)((float)(dy + 1) * ey / (float)dh), y;
        if (y1 > sh) y1 = sh;
        if (y1 <= y0) y1 = y0 + 1;
        if (y0 >= sh) { y0 = sh - 1; y1 = sh; }
        memset(acc, 0, sizeof(uint32_t) * sw);
        for (y = y0; y < y1; ++y) {
            const uint8_t *r = src + (size_t)y * ss;
            for (x = 0; x < sw; ++x) acc[x] += r[x];
        }
        for (dx = 0; dx < dw; ++dx) {
            int x0 = xb[dx], x1 = xb[dx + 1];
            uint32_t sum = 0, n, rc, v;
            if (x1 <= x0) x1 = x0 + 1;
            if (x0 >= sw) { x0 = sw - 1; x1 = sw; }
            for (x = x0; x < x1; ++x) sum += acc[x];
            n = (uint32_t)(x1 - x0) * (uint32_t)(y1 - y0);
            rc = (65536u + n / 2) / n;
            v = (sum * rc + 32768u) >> 16;
            dst[(size_t)dy * ds + dx] = (uint8_t)(v > 255 ? 255 : v);
        }
    }
    bump_free(bp, acc); bump_free(bp, xb);
    return 1;
}

static int lanczos(const uint8_t *src, int ss, int sw, int sh, uint8_t *dst, int ds, int dw, int dh, float ex, float ey, Bump *bp) {
    Axis ax, ay;
    int32_t *acc;
    uint16_t *row;
    int dy, dx, j, x;
    if (!axis_build(&ax, sw, dw, ex, bp)) return 0;
    if (!axis_build(&ay, sh, dh, ey, bp)) { axis_free(&ax, bp); return 0; }
    acc = bump_alloc(bp, sizeof(int32_t) * sw);
    row = bump_alloc(bp, sizeof(uint16_t) * sw);
    if (!acc || !row) { bump_free(bp, acc); bump_free(bp, row); axis_free(&ax, bp); axis_free(&ay, bp); return 0; }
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
    bump_free(bp, acc); bump_free(bp, row); axis_free(&ax, bp); axis_free(&ay, bp);
    return 1;
}

int imgscale_plane_e(const uint8_t *src, int ss, int sw, int sh, uint8_t *dst, int ds, int dw, int dh,
                     int mode, float ex, float ey, Bump *bp) {
    if (sw == dw && sh == dh && ex == (float)sw && ey == (float)sh) {
        int y;
        for (y = 0; y < sh; ++y) memcpy(dst + (size_t)y * ds, src + (size_t)y * ss, sw);
        return 1;
    }
    if (mode == IMGSCALE_AUTO)
        mode = (ex >= 3.0f * (float)dw && ey >= 3.0f * (float)dh) ? IMGSCALE_BOX : IMGSCALE_LANCZOS;
    if (mode == IMGSCALE_BOX && (dw > sw || dh > sh)) mode = IMGSCALE_LANCZOS;
    return mode == IMGSCALE_BOX ? box(src, ss, sw, sh, dst, ds, dw, dh, ex, ey, bp)
                                : lanczos(src, ss, sw, sh, dst, ds, dw, dh, ex, ey, bp);
}

int imgscale_plane_b(const uint8_t *src, int ss, int sw, int sh, uint8_t *dst, int ds, int dw, int dh,
                     int mode, Bump *bp) {
    return imgscale_plane_e(src, ss, sw, sh, dst, ds, dw, dh, mode, (float)sw, (float)sh, bp);
}

int imgscale_plane(const uint8_t *src, int ss, int sw, int sh, uint8_t *dst, int ds, int dw, int dh, int mode) {
    return imgscale_plane_b(src, ss, sw, sh, dst, ds, dw, dh, mode, NULL);
}

void imgscale_prepare(void) { lut_init(); }
int imgscale_lut_ready(void) { return g_lut_ready; }

/* Worst-case arena bytes for one imgscale_plane_b() call. */
size_t imgscale_arena_bytes(int sw, int sh, int dw, int dh) {
    size_t axw = (size_t)dw * (4 + 4 + sizeof(size_t)) + ((size_t)6 * (size_t)(sw > dw ? sw : dw) + 3U * (size_t)dw + 64U) * 2U + 64U;
    size_t axh = (size_t)dh * (4 + 4 + sizeof(size_t)) + ((size_t)6 * (size_t)(sh > dh ? sh : dh) + 3U * (size_t)dh + 64U) * 2U + 64U;
    return axw + axh + (size_t)sw * 6U + (size_t)dw * 4U + 256U;
}
