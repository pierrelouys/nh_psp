#include "jpegfast.h"
#include "mebump.h"
#include <string.h>

#define MAXC 3

typedef struct {
    uint16_t lut[512];               /* (len << 8) | sym for codes <= 9 bits */
    int32_t maxcode[18];
    int32_t mincode[18];
    int16_t valptr[18];
    uint8_t vals[256];
    int present;
} Huff;

typedef struct {
    int id, h, v, tq, td, ta;
    int blocks_w, blocks_h;          /* in 8x8 blocks, padded to whole MCUs */
    int pred;
} Comp;

typedef struct {
    const uint8_t *p, *end;
    uint32_t buf;
    int cnt;
} Br;

typedef struct {
    int width, height, ncomp, hmax, vmax, mcux, mcuy, restart;
    Comp comp[MAXC];
    uint16_t qt[4][64];              /* zigzag order as stored in the file */
    int qt_present[4];
    Huff dc[4], ac[4];
    const uint8_t *scan;             /* start of entropy data */
    const uint8_t *end;
} Hdr;

static const uint8_t kZz[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15,
    23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

/* ---------------------------------------------------------------- headers */

static int build_huff(Huff *h, const uint8_t *counts, const uint8_t *vals, int nvals) {
    int code = 0, k = 0, l, i;
    memset(h->lut, 0, sizeof(h->lut));
    for (l = 1; l <= 16; ++l) {
        h->valptr[l] = (int16_t)k;
        h->mincode[l] = code;
        for (i = 0; i < counts[l - 1]; ++i, ++k, ++code) {
            if (l <= 9) {
                int base = code << (9 - l), n = 1 << (9 - l), j;
                if (k >= nvals || base + n > 512) return 0;
                for (j = 0; j < n; ++j) h->lut[base + j] = (uint16_t)((l << 8) | vals[k]);
            }
        }
        h->maxcode[l] = counts[l - 1] ? code - 1 : -1;
        if (code > (1 << l)) return 0;
        code <<= 1;
    }
    h->maxcode[17] = 0x7fffffff;
    memcpy(h->vals, vals, (size_t)nvals);
    h->present = 1;
    return 1;
}

int jpegf_info(const uint8_t *data, size_t len, JpegInfo *info) {
    size_t pos = 2;
    if (len < 4 || data[0] != 0xFF || data[1] != 0xD8) return 0;
    while (pos + 4 <= len) {
        unsigned marker;
        size_t seg;
        while (pos < len && data[pos] != 0xFF) ++pos;
        while (pos < len && data[pos] == 0xFF) ++pos;
        if (pos >= len) return 0;
        marker = data[pos++];
        if (marker == 0xD9 || marker == 0xDA) return 0;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (pos + 2 > len) return 0;
        seg = ((size_t)data[pos] << 8) | data[pos + 1];
        if (seg < 2 || seg > len - pos) return 0;
        if (marker == 0xC0 || marker == 0xC1) {
            const uint8_t *s = data + pos + 2;
            int nc, i, hm = 1, vm = 1;
            if (seg < 8 || s[0] != 8) return 0;
            nc = s[5];
            if ((nc != 1 && nc != 3) || seg < (size_t)(8 + 3 * nc)) return 0;
            for (i = 0; i < nc; ++i) {
                int hh = s[7 + 3 * i] >> 4, vv = s[7 + 3 * i] & 15;
                if (hh < 1 || hh > 4 || vv < 1 || vv > 4) return 0;
                if (hh > hm) hm = hh;
                if (vv > vm) vm = vv;
            }
            if (nc == 1 && (s[7] != 0x11 && s[7] != 0x22 && s[7] != 0x21 && s[7] != 0x12)) return 0;
            info->height = (s[1] << 8) | s[2];
            info->width = (s[3] << 8) | s[4];
            info->ncomp = nc;
            for (i = 0; i < 3; ++i) {
                info->hs[i] = i < nc ? (s[7 + 3 * i] >> 4) : 0;
                info->vs[i] = i < nc ? (s[7 + 3 * i] & 15) : 0;
            }
            return info->width > 0 && info->height > 0;
        }
        if (marker >= 0xC2 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
            return 0;
        pos += seg;
    }
    return 0;
}

int jpegf_pick_denom(int w, int h, int tw, int th) {
    int d = 1;
    if (tw <= 0 || th <= 0) return 1;
    while (d < 8 && (w + 2 * d - 1) / (2 * d) >= tw && (h + 2 * d - 1) / (2 * d) >= th) d *= 2;
    return d;
}

static int parse_headers(Hdr *H, const uint8_t *data, size_t len, const char **err) {
    size_t pos = 2;
    int have_sof = 0, i;
    memset(H, 0, sizeof(*H));
    H->end = data + len;
    if (len < 4 || data[0] != 0xFF || data[1] != 0xD8) { *err = "JPEG: not a JPEG"; return 0; }
    while (pos + 2 <= len) {
        unsigned marker;
        size_t seg;
        const uint8_t *s;
        while (pos < len && data[pos] != 0xFF) ++pos;
        while (pos < len && data[pos] == 0xFF) ++pos;
        if (pos >= len) break;
        marker = data[pos++];
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) continue;
        if (marker == 0xD9) break;
        if (pos + 2 > len) break;
        seg = ((size_t)data[pos] << 8) | data[pos + 1];
        if (seg < 2 || seg > len - pos) { *err = "JPEG: bad segment"; return 0; }
        s = data + pos + 2;
        seg -= 2;
        switch (marker) {
        case 0xDB:
            while (seg >= 1) {
                int pq = s[0] >> 4, tq = s[0] & 15, k;
                size_t need = 1 + (pq ? 128 : 64);
                if (tq > 3 || seg < need) { *err = "JPEG: bad DQT"; return 0; }
                for (k = 0; k < 64; ++k)
                    H->qt[tq][k] = pq ? (uint16_t)((s[1 + 2 * k] << 8) | s[2 + 2 * k]) : s[1 + k];
                H->qt_present[tq] = 1;
                s += need; seg -= need;
            }
            break;
        case 0xC4:
            while (seg >= 17) {
                int tc = s[0] >> 4, th = s[0] & 15, n = 0, k;
                for (k = 0; k < 16; ++k) n += s[1 + k];
                if (th > 3 || tc > 1 || n > 256 || seg < (size_t)(17 + n)) { *err = "JPEG: bad DHT"; return 0; }
                if (!build_huff(tc ? &H->ac[th] : &H->dc[th], s + 1, s + 17, n)) { *err = "JPEG: bad Huffman table"; return 0; }
                s += 17 + n; seg -= (size_t)(17 + n);
            }
            break;
        case 0xC0: case 0xC1:
            if (seg < 6 || s[0] != 8) { *err = "JPEG: unsupported precision"; return 0; }
            H->height = (s[1] << 8) | s[2];
            H->width = (s[3] << 8) | s[4];
            H->ncomp = s[5];
            if ((H->ncomp != 1 && H->ncomp != 3) || seg < (size_t)(6 + 3 * H->ncomp)) { *err = "JPEG: unsupported components"; return 0; }
            for (i = 0; i < H->ncomp; ++i) {
                H->comp[i].id = s[6 + 3 * i];
                H->comp[i].h = s[7 + 3 * i] >> 4;
                H->comp[i].v = s[7 + 3 * i] & 15;
                H->comp[i].tq = s[8 + 3 * i] & 3;
                if (H->comp[i].h < 1 || H->comp[i].h > 4 || H->comp[i].v < 1 || H->comp[i].v > 4) { *err = "JPEG: bad sampling"; return 0; }
                if (H->comp[i].h > H->hmax) H->hmax = H->comp[i].h;
                if (H->comp[i].v > H->vmax) H->vmax = H->comp[i].v;
            }
            have_sof = 1;
            break;
        case 0xDD:
            if (seg >= 2) H->restart = (s[0] << 8) | s[1];
            break;
        case 0xDA: {
            int ns;
            if (!have_sof || seg < 1) { *err = "JPEG: SOS before SOF"; return 0; }
            ns = s[0];
            if (ns != H->ncomp || seg < (size_t)(1 + 2 * ns + 3)) { *err = "JPEG: multi-scan not supported"; return 0; }
            for (i = 0; i < ns; ++i) {
                int cid = s[1 + 2 * i], j, found = 0;
                for (j = 0; j < H->ncomp; ++j)
                    if (H->comp[j].id == cid) {
                        H->comp[j].td = s[2 + 2 * i] >> 4;
                        H->comp[j].ta = s[2 + 2 * i] & 15;
                        found = 1;
                    }
                if (!found || H->comp[i].td > 3 || H->comp[i].ta > 3) { *err = "JPEG: bad scan components"; return 0; }
            }
            H->scan = data + pos + 2 + seg;
            if (H->width <= 0 || H->height <= 0) { *err = "JPEG: zero size"; return 0; }
            H->mcux = (H->width + 8 * H->hmax - 1) / (8 * H->hmax);
            H->mcuy = (H->height + 8 * H->vmax - 1) / (8 * H->vmax);
            for (i = 0; i < H->ncomp; ++i) {
                H->comp[i].blocks_w = H->mcux * H->comp[i].h;
                H->comp[i].blocks_h = H->mcuy * H->comp[i].v;
                if (!H->qt_present[H->comp[i].tq] || !H->dc[H->comp[i].td].present || !H->ac[H->comp[i].ta].present) {
                    *err = "JPEG: missing table";
                    return 0;
                }
            }
            return 1;
        }
        default:
            if (marker >= 0xC2 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
                *err = "JPEG: progressive/arithmetic not supported";
                return 0;
            }
            break;
        }
        pos += 2 + (size_t)((data[pos] << 8) | data[pos + 1]) - 2;
    }
    *err = "JPEG: no scan found";
    return 0;
}

/* Shared by jpegf_decode() (real header) and jpegf_plane_extent() (jpegf_info() data) so the two can
 * never disagree about a plane's size. */
static void plane_extent(int width, int height, int h, int v, int hmax, int vmax, int denom,
                         int *cw, int *ch, float *ex, float *ey) {
    *cw = (int)(((long long)width * h + (long long)hmax * denom - 1) / ((long long)hmax * denom));
    *ex = (float)width * (float)h / ((float)hmax * (float)denom);
    *ey = (float)height * (float)v / ((float)vmax * (float)denom);
    *ch = (int)(((long long)height * v + (long long)vmax * denom - 1) / ((long long)vmax * denom));
}

static void info_max_sampling(const JpegInfo *info, int *hmax, int *vmax) {
    int i;
    *hmax = 1; *vmax = 1;
    for (i = 0; i < info->ncomp; ++i) {
        if (info->hs[i] > *hmax) *hmax = info->hs[i];
        if (info->vs[i] > *vmax) *vmax = info->vs[i];
    }
}

void jpegf_plane_extent(const JpegInfo *info, int denom, int i, int *cw, int *ch, float *ex, float *ey) {
    int hmax, vmax;
    info_max_sampling(info, &hmax, &vmax);
    plane_extent(info->width, info->height, info->hs[i], info->vs[i], hmax, vmax, denom, cw, ch, ex, ey);
}

size_t jpegf_arena_bytes(const JpegInfo *info, int denom) {
    /* exactly what jpegf_decode() allocates: the header plus one plane per component, each made of
     * mcux*h x mcuy*v blocks of (8/denom)^2 samples; every bump allocation rounds up to 16 bytes */
    size_t bs = (size_t)(8 / denom), total = sizeof(Hdr) + 64 + 512;
    size_t mcux, mcuy;
    int hmax, vmax, i;
    info_max_sampling(info, &hmax, &vmax);
    mcux = ((size_t)info->width + 8U * (size_t)hmax - 1U) / (8U * (size_t)hmax);
    mcuy = ((size_t)info->height + 8U * (size_t)vmax - 1U) / (8U * (size_t)vmax);
    for (i = 0; i < info->ncomp; ++i)
        total += mcux * (size_t)info->hs[i] * bs * mcuy * (size_t)info->vs[i] * bs + 64U;
    return total;
}

/* ---------------------------------------------------------- bit reading */

static void fill(Br *b) {
    while (b->cnt <= 24) {
        uint32_t byte = 0;
        if (b->p < b->end) {
            byte = *b->p;
            if (byte == 0xFF) {
                if (b->p + 1 < b->end && b->p[1] == 0) { b->p += 2; }
                else byte = 0;                      /* marker: feed zeros, do not advance */
            } else {
                b->p++;
            }
        }
        b->buf |= byte << (24 - b->cnt);
        b->cnt += 8;
    }
}

static inline int huff_decode(Br *b, const Huff *h) {
    uint32_t e;
    int l;
    if (b->cnt < 16) fill(b);
    e = h->lut[b->buf >> 23];
    if (e) {
        int n = (int)(e >> 8);
        b->buf <<= n; b->cnt -= n;
        return (int)(e & 255);
    }
    for (l = 10; l <= 16; ++l) {
        int32_t code = (int32_t)(b->buf >> (32 - l));
        if (h->maxcode[l] >= 0 && code <= h->maxcode[l] && code >= h->mincode[l]) {
            b->buf <<= l; b->cnt -= l;
            return h->vals[h->valptr[l] + code - h->mincode[l]];
        }
    }
    return -1;
}

static inline int receive_extend(Br *b, int s) {
    int v;
    if (s == 0) return 0;
    if (b->cnt < 16) fill(b);
    v = (int)(b->buf >> (32 - s));
    b->buf <<= s; b->cnt -= s;
    return v < (1 << (s - 1)) ? v - (1 << s) + 1 : v;
}

/* ------------------------------------------------------------------ IDCT */

#define CB 13
#define P1 2
#define F_0_298 2446
#define F_0_390 3196
#define F_0_541 4433
#define F_0_765 6270
#define F_0_899 7373
#define F_1_175 9633
#define F_1_501 12299
#define F_1_847 15137
#define F_1_961 16069
#define F_2_053 16819
#define F_2_562 20995
#define F_3_072 25172
#define DESCALE(x, n) (((x) + (1 << ((n)-1))) >> (n))

static inline uint8_t clamp8(int v) { return (uint8_t)((v & ~255) ? (v < 0 ? 0 : 255) : v); }

static void idct8(const int16_t *in, uint8_t *out, int stride) {
    int ws[64], c, r;
    for (c = 0; c < 8; ++c) {
        const int16_t *ip = in + c;
        int *wp = ws + c;
        int t0, t1, t2, t3, t10, t11, t12, t13, z1, z2, z3, z4, z5;
        if (!ip[8] && !ip[16] && !ip[24] && !ip[32] && !ip[40] && !ip[48] && !ip[56]) {
            int dc = ip[0] << P1;
            for (r = 0; r < 8; ++r) wp[8 * r] = dc;
            continue;
        }
        z2 = ip[16]; z3 = ip[48];
        z1 = (z2 + z3) * F_0_541;
        t2 = z1 + z3 * (-F_1_847);
        t3 = z1 + z2 * F_0_765;
        z2 = ip[0]; z3 = ip[32];
        t0 = (z2 + z3) << CB;
        t1 = (z2 - z3) << CB;
        t10 = t0 + t3; t13 = t0 - t3; t11 = t1 + t2; t12 = t1 - t2;
        t0 = ip[56]; t1 = ip[40]; t2 = ip[24]; t3 = ip[8];
        z1 = t0 + t3; z2 = t1 + t2; z3 = t0 + t2; z4 = t1 + t3;
        z5 = (z3 + z4) * F_1_175;
        t0 *= F_0_298; t1 *= F_2_053; t2 *= F_3_072; t3 *= F_1_501;
        z1 *= -F_0_899; z2 *= -F_2_562; z3 *= -F_1_961; z4 *= -F_0_390;
        z3 += z5; z4 += z5;
        t0 += z1 + z3; t1 += z2 + z4; t2 += z2 + z3; t3 += z1 + z4;
        wp[0] = DESCALE(t10 + t3, CB - P1);  wp[56] = DESCALE(t10 - t3, CB - P1);
        wp[8] = DESCALE(t11 + t2, CB - P1);  wp[48] = DESCALE(t11 - t2, CB - P1);
        wp[16] = DESCALE(t12 + t1, CB - P1); wp[40] = DESCALE(t12 - t1, CB - P1);
        wp[24] = DESCALE(t13 + t0, CB - P1); wp[32] = DESCALE(t13 - t0, CB - P1);
    }
    for (r = 0; r < 8; ++r) {
        const int *wp = ws + r * 8;
        uint8_t *op = out + (size_t)r * stride;
        int t0, t1, t2, t3, t10, t11, t12, t13, z1, z2, z3, z4, z5;
        z2 = wp[2]; z3 = wp[6];
        z1 = (z2 + z3) * F_0_541;
        t2 = z1 + z3 * (-F_1_847);
        t3 = z1 + z2 * F_0_765;
        t0 = (wp[0] + wp[4]) << CB;
        t1 = (wp[0] - wp[4]) << CB;
        t10 = t0 + t3; t13 = t0 - t3; t11 = t1 + t2; t12 = t1 - t2;
        t0 = wp[7]; t1 = wp[5]; t2 = wp[3]; t3 = wp[1];
        z1 = t0 + t3; z2 = t1 + t2; z3 = t0 + t2; z4 = t1 + t3;
        z5 = (z3 + z4) * F_1_175;
        t0 *= F_0_298; t1 *= F_2_053; t2 *= F_3_072; t3 *= F_1_501;
        z1 *= -F_0_899; z2 *= -F_2_562; z3 *= -F_1_961; z4 *= -F_0_390;
        z3 += z5; z4 += z5;
        t0 += z1 + z3; t1 += z2 + z4; t2 += z2 + z3; t3 += z1 + z4;
#define S(n) (CB + P1 + 3)
        op[0] = clamp8(DESCALE(t10 + t3, S(0)) + 128); op[7] = clamp8(DESCALE(t10 - t3, S(0)) + 128);
        op[1] = clamp8(DESCALE(t11 + t2, S(0)) + 128); op[6] = clamp8(DESCALE(t11 - t2, S(0)) + 128);
        op[2] = clamp8(DESCALE(t12 + t1, S(0)) + 128); op[5] = clamp8(DESCALE(t12 - t1, S(0)) + 128);
        op[3] = clamp8(DESCALE(t13 + t0, S(0)) + 128); op[4] = clamp8(DESCALE(t13 - t0, S(0)) + 128);
#undef S
    }
}

/* Reduced-size inverse transforms: N-point orthonormal IDCT of the top-left
 * NxN coefficients, scaled by N/8 (so DC keeps the block mean). Q12 matrices. */
static const int16_t kM4[4][4] = {{2048, 2676, 2048, 1108}, {2048, 1108, -2048, -2676},
                                  {2048, -1108, -2048, 2676}, {2048, -2676, 2048, -1108}};
static const int16_t kM2[2][2] = {{2896, 2896}, {2896, -2896}};

static void idct_small(const int16_t *in, uint8_t *out, int stride, int n) {
    int x, y, u, v;
    int tmp[4][4];
    const int16_t *m = n == 4 ? &kM4[0][0] : &kM2[0][0];
    int shift = n == 4 ? 1 : 2;   /* N/8 = 1/2 or 1/4 */
    for (v = 0; v < n; ++v)
        for (x = 0; x < n; ++x) {
            int s = 0;
            for (u = 0; u < n; ++u) s += m[x * n + u] * in[u * 8 + v];
            tmp[x][v] = (s + 2048) >> 12;
        }
    for (x = 0; x < n; ++x)
        for (y = 0; y < n; ++y) {
            int s = 0;
            for (v = 0; v < n; ++v) s += m[y * n + v] * tmp[x][v];
            s = (s + (1 << (11 + shift))) >> (12 + shift);
            out[(size_t)x * stride + y] = clamp8(s + 128);
        }
}

/* ---------------------------------------------------------------- decode */

int jpegf_decode(const uint8_t *data, size_t len, int denom, JpegPlanes *out,
                 void *arena, size_t arena_size, const char **err_out) {
    Bump bump;
    Hdr *H;
    const char *err = "JPEG: decode error";
    int16_t coef[64];
    Br br;
    int mx, my, i, bs, restart_left, ok = 0, bx, by;
    uint8_t *planes[MAXC] = {0, 0, 0};
    int stride[MAXC];

    bump_init(&bump, arena, arena_size);
    H = (Hdr *)bump_alloc(&bump, sizeof(Hdr));
    if (!H) { *err_out = "JPEG: arena allocation failed"; return 0; }
    if (!parse_headers(H, data, len, &err)) { *err_out = err; return 0; }
    if (denom != 1 && denom != 2 && denom != 4 && denom != 8) denom = 1;
    bs = 8 / denom;
    for (i = 0; i < H->ncomp; ++i) {
        stride[i] = H->comp[i].blocks_w * bs;
        planes[i] = (uint8_t *)bump_alloc(&bump, (size_t)stride[i] * (size_t)H->comp[i].blocks_h * (size_t)bs);
        if (!planes[i]) { *err_out = "JPEG: arena allocation failed"; return 0; }
        H->comp[i].pred = 0;
    }
    br.p = H->scan; br.end = H->end; br.buf = 0; br.cnt = 0;
    restart_left = H->restart;

    for (my = 0; my < H->mcuy; ++my) {
        for (mx = 0; mx < H->mcux; ++mx) {
            if (H->restart && restart_left == 0) {
                /* byte-align, locate RSTn, reset predictors */
                br.buf = 0; br.cnt = 0;
                while (br.p + 1 < br.end && !(br.p[0] == 0xFF && br.p[1] >= 0xD0 && br.p[1] <= 0xD7)) ++br.p;
                if (br.p + 1 >= br.end) { err = "JPEG: missing restart marker"; goto done; }
                br.p += 2;
                for (i = 0; i < H->ncomp; ++i) H->comp[i].pred = 0;
                restart_left = H->restart;
            }
            for (i = 0; i < H->ncomp; ++i) {
                Comp *c = &H->comp[i];
                const Huff *hd = &H->dc[c->td], *ha = &H->ac[c->ta];
                const uint16_t *qz = H->qt[c->tq];
                for (by = 0; by < c->v; ++by)
                    for (bx = 0; bx < c->h; ++bx) {
                        int s, k = 1, maxk = 0;
                        uint8_t *dst = planes[i] + (size_t)(my * c->v + by) * bs * stride[i] + (size_t)(mx * c->h + bx) * bs;
                        memset(coef, 0, sizeof(coef));
                        s = huff_decode(&br, hd);
                        if (s < 0 || s > 15) { err = "JPEG: bad DC code"; goto done; }
                        c->pred += receive_extend(&br, s);
                        coef[0] = (int16_t)(c->pred * qz[0]);
                        while (k < 64) {
                            int rs = huff_decode(&br, ha), r, sz, v;
                            if (rs < 0) { err = "JPEG: bad AC code"; goto done; }
                            r = rs >> 4; sz = rs & 15;
                            if (sz == 0) {
                                if (r == 15) { k += 16; continue; }
                                break;
                            }
                            k += r;
                            if (k > 63) { err = "JPEG: AC overrun"; goto done; }
                            v = receive_extend(&br, sz);
                            coef[kZz[k]] = (int16_t)(v * qz[k]);
                            maxk = k;
                            ++k;
                        }
                        if (denom == 8) {
                            *dst = clamp8(((coef[0] + 4) >> 3) + 128);
                        } else if (denom == 1) {
                            if (maxk == 0) {
                                int d = ((coef[0] + 4) >> 3) + 128, rr;
                                uint8_t v8 = clamp8(d);
                                for (rr = 0; rr < 8; ++rr) memset(dst + (size_t)rr * stride[i], v8, 8);
                            } else {
                                idct8(coef, dst, stride[i]);
                            }
                        } else {
                            idct_small(coef, dst, stride[i], 8 / denom);
                        }
                    }
            }
            if (H->restart) --restart_left;
        }
    }
    ok = 1;
done:
    if (!ok) { *err_out = err; return 0; }
    out->ncomp = H->ncomp;
    out->denom = denom;
    out->width = (H->width + denom - 1) / denom;
    out->height = (H->height + denom - 1) / denom;
    for (i = 0; i < H->ncomp; ++i) {
        out->plane[i] = planes[i];
        out->stride[i] = stride[i];
        plane_extent(H->width, H->height, H->comp[i].h, H->comp[i].v, H->hmax, H->vmax, denom,
                     &out->cw[i], &out->ch[i], &out->ex[i], &out->ey[i]);
    }
    return 1;
}

void jpegf_yuv444_row_to_native(const uint8_t *y, const uint8_t *u, const uint8_t *v, uint32_t *dst, int w) {
    int x;
    for (x = 0; x < w; ++x) {
        int Y = y[x];
        if (!u) {
            dst[x] = (uint32_t)Y | ((uint32_t)Y << 8) | ((uint32_t)Y << 16) | 0xFF000000u;
        } else {
            int cb = u[x] - 128, cr = v[x] - 128;
            int r = Y + ((91881 * cr + 32768) >> 16);
            int g = Y + ((-22554 * cb - 46802 * cr + 32768) >> 16);
            int b = Y + ((116130 * cb + 32768) >> 16);
            dst[x] = (uint32_t)clamp8(r) | ((uint32_t)clamp8(g) << 8) | ((uint32_t)clamp8(b) << 16) | 0xFF000000u;
        }
    }
}
