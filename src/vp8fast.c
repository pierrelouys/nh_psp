/* vp8fast: VP8 key-frame decoder for lossy WebP. See vp8fast.h.
 *
 * Bitstream behaviour follows RFC 6386; the structure (work buffer with a
 * 32-byte stride, delayed loop filter, saved unfiltered top samples) mirrors
 * the well-known libwebp design because that is what keeps the PSP's tiny
 * data cache happy. Constant tables live in vp8_tables.h (RFC 6386 data).
 */
#include "vp8fast.h"
#include "vp8_tables.h"
#include "mebump.h"
#include <stdlib.h>
#include <string.h>

#define BPS 32
#define Y_OFF (BPS * 1 + 8)
#define U_OFF (Y_OFF + BPS * 16 + BPS)
#define V_OFF (U_OFF + 16)
#define WORK_SIZE (BPS * 17 + BPS * 9 + 32)

static char g_err[96];
static void set_err(const char *msg) {
    size_t n = strlen(msg);
    if (n >= sizeof(g_err)) n = sizeof(g_err) - 1;
    memcpy(g_err, msg, n);
    g_err[n] = 0;
}
const char *vp8f_error(void) { return g_err[0] ? g_err : "none"; }
#define SETERR(d, msg) ((d)->err = (msg))

/* ------------------------------------------------------------------ tables */

static uint8_t g_clip1_store[255 + 511 + 1];   /* clip to [0,255], index -255..510 */
static int8_t g_sclip1_store[1020 + 1020 + 1]; /* [-1020,1020] -> [-128,127]       */
static int8_t g_sclip2_store[112 + 112 + 1];   /* [-112,112]   -> [-16,15]         */
static uint8_t g_abs0_store[255 + 255 + 1];    /* |x|, x in [-255,255]             */
static uint8_t g_yclip_store[1024];            /* RGB clamp, index = v + 288       */
static uint8_t g_ky[256];                      /* (298*y)>>8, clamped to 8 bit     */
static int g_tables_ready;
#define CLIP1(v) (g_clip1_store[255 + (v)])
#define SCLIP1(v) (g_sclip1_store[1020 + (v)])
#define SCLIP2(v) (g_sclip2_store[112 + (v)])
#define ABS0(v) (g_abs0_store[255 + (v)])
#define YCLIP(v) (g_yclip_store[288 + (v)])

static void init_tables(void) {
    int i;
    if (g_tables_ready) return;
    for (i = -255; i <= 510; ++i) g_clip1_store[255 + i] = (uint8_t)(i < 0 ? 0 : i > 255 ? 255 : i);
    for (i = -1020; i <= 1020; ++i) g_sclip1_store[1020 + i] = (int8_t)(i < -128 ? -128 : i > 127 ? 127 : i);
    for (i = -112; i <= 112; ++i) g_sclip2_store[112 + i] = (int8_t)(i < -16 ? -16 : i > 15 ? 15 : i);
    for (i = -255; i <= 255; ++i) g_abs0_store[255 + i] = (uint8_t)(i < 0 ? -i : i);
    for (i = -288; i < 736; ++i) g_yclip_store[288 + i] = (uint8_t)(i < 0 ? 0 : i > 255 ? 255 : i);
    for (i = 0; i < 256; ++i) {
        int v = (298 * i) >> 8;
        g_ky[i] = (uint8_t)(v > 255 ? 255 : v);
    }
    g_tables_ready = 1;
}

/* Renormalisation shift for a true range in 1..255 (a table instead of clz:
 * keeps the code free of instructions the Media Engine may not implement). */
static const uint8_t kNorm[256] = {
  0,7,6,6,5,5,5,5,4,4,4,4,4,4,4,4,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,
  2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,
  1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
  1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};

/* ------------------------------------------------------------- bit reader */

typedef struct {
    const uint8_t *buf, *end;
    uint32_t value;
    uint32_t range;  /* true range - 1 */
    int bits;
    int eof;
} Br;

static void br_init(Br *br, const uint8_t *start, size_t size) {
    br->buf = start;
    br->end = start + size;
    br->range = 255 - 1;
    br->value = 0;
    br->bits = -8;
    br->eof = 0;
}

static void br_load_final(Br *br) {
    if (br->buf < br->end) {
        br->bits += 8;
        br->value = (uint32_t)*br->buf++ | (br->value << 8);
    } else if (!br->eof) {
        br->value <<= 8;
        br->bits += 8;
        br->eof = 1;
    } else {
        br->bits = 0;  /* keep going without undefined shifts */
    }
}

static inline void br_load(Br *br) {
    if (br->buf + 3 <= br->end) {
        uint32_t b = ((uint32_t)br->buf[0] << 16) | ((uint32_t)br->buf[1] << 8) | br->buf[2];
        br->buf += 3;
        br->value = (br->value << 24) | b;
        br->bits += 24;
    } else {
        br_load_final(br);
    }
}

static inline int br_bit(Br *br, int prob) {
    uint32_t range = br->range;
    int pos, bit;
    uint32_t split, value;
    if (br->bits < 0) br_load(br);
    pos = br->bits;
    split = (range * (uint32_t)prob) >> 8;
    value = br->value >> pos;
    bit = value > split;
    if (bit) {
        range -= split;
        br->value -= (split + 1) << pos;
    } else {
        range = split + 1;
    }
    {
        int shift = kNorm[range];
        range <<= shift;
        br->bits -= shift;
    }
    br->range = range - 1;
    return bit;
}

static uint32_t br_value(Br *br, int bits) {
    uint32_t v = 0;
    while (bits-- > 0) v |= (uint32_t)br_bit(br, 0x80) << bits;
    return v;
}
static int br_flag(Br *br) { return br_bit(br, 0x80); }
static int br_signed_value(Br *br, int bits) {
    int v = (int)br_value(br, bits);
    return br_flag(br) ? -v : v;
}

/* ---------------------------------------------------------------- decoder */

typedef uint8_t Band[3][11];

typedef struct { int y1[2], y2[2], uv[2]; } Dq;
typedef struct { uint8_t limit, ilevel, hev, inner; } FInfo;

typedef struct {
    Br br;
    Br parts[8];
    int num_parts;
    int width, height, mb_w, mb_h;

    int use_segment, update_map, absolute_delta;
    int seg_quant[4], seg_filter[4];
    uint8_t seg_probs[3];

    int simple, level, sharpness, use_lf_delta;
    int ref_lf_delta[4], mode_lf_delta[4];
    int filter_type;

    Dq dqm[4];
    FInfo fstr[4][2];

    Band probas[4][8];
    const Band *bands[4][17];
    int use_skip_proba, skip_p;

    /* per-frame scratch */
    uint8_t *intra_t;      /* 4 per macroblock column               */
    uint8_t intra_l[4];
    uint8_t *nz_t;         /* per column: bits 0-3 Y, 4-5 U, 6-7 V  */
    uint8_t *nz_dc_t;
    uint8_t nz_l, nz_dc_l;
    uint8_t *top_y, *top_u, *top_v;
    FInfo *finfo;          /* current row                           */
    int16_t *coeffs;       /* 384 per macroblock                    */
    uint8_t *work;         /* BPS-strided prediction work area      */
    void *scratch;
    Bump *bump;
    const char *err;
} Dec;

static const uint8_t kZigzag[16] = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};
static const uint8_t kBands[17] = {0, 1, 2, 3, 6, 4, 5, 6, 6, 6, 6, 6, 6, 6, 6, 7, 0};
static const uint8_t kCat3[] = {173, 148, 140, 0};
static const uint8_t kCat4[] = {176, 155, 140, 135, 0};
static const uint8_t kCat5[] = {180, 157, 141, 134, 130, 0};
static const uint8_t kCat6[] = {254, 254, 243, 230, 196, 177, 153, 140, 133, 130, 129, 0};
static const uint8_t *const kCat3456[] = {kCat3, kCat4, kCat5, kCat6};

enum { B_DC = 0, B_TM, B_VE, B_HE, B_RD, B_VR, B_LD, B_VL, B_HD, B_HU };
static const int8_t kYModesIntra4[18] = {
    -B_DC, 1, -B_TM, 2, -B_VE, 3, 4, 6, -B_HE, 5, -B_RD, -B_VR, -B_LD, 7, -B_VL, 8, -B_HD, -B_HU};

static int clip_i(int v, int max) { return v < 0 ? 0 : v > max ? max : v; }

static int parse_headers(Dec *d, const uint8_t *buf, size_t size) {
    uint32_t bits;
    size_t part_len;
    const uint8_t *first;
    Br *br = &d->br;
    int i, t, b, c, p;
    int base_q0, dqy1_dc, dqy2_dc, dqy2_ac, dquv_dc, dquv_ac;

    if (size < 10) { SETERR(d, "VP8 header truncated"); return 0; }
    bits = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16);
    if (bits & 1) { SETERR(d, "VP8 inter frame not supported"); return 0; }
    if (((bits >> 1) & 7) > 3) { SETERR(d, "VP8 bad profile"); return 0; }
    if (!((bits >> 4) & 1)) { SETERR(d, "VP8 frame not displayable"); return 0; }
    part_len = bits >> 5;
    buf += 3; size -= 3;
    if (buf[0] != 0x9d || buf[1] != 0x01 || buf[2] != 0x2a) { SETERR(d, "VP8 bad start code"); return 0; }
    d->width = (buf[3] | (buf[4] << 8)) & 0x3fff;
    d->height = (buf[5] | (buf[6] << 8)) & 0x3fff;
    buf += 7; size -= 7;
    if (d->width <= 0 || d->height <= 0) { SETERR(d, "VP8 zero dimension"); return 0; }
    if (part_len > size) { SETERR(d, "VP8 bad partition length"); return 0; }
    first = buf;
    br_init(br, first, part_len);
    d->mb_w = (d->width + 15) >> 4;
    d->mb_h = (d->height + 15) >> 4;

    br_value(br, 2);  /* colour space, clamp type */

    /* segment header */
    d->use_segment = br_flag(br);
    d->update_map = 0;
    d->absolute_delta = 1;
    memset(d->seg_quant, 0, sizeof(d->seg_quant));
    memset(d->seg_filter, 0, sizeof(d->seg_filter));
    d->seg_probs[0] = d->seg_probs[1] = d->seg_probs[2] = 255;
    if (d->use_segment) {
        d->update_map = br_flag(br);
        if (br_flag(br)) {
            d->absolute_delta = br_flag(br);
            for (i = 0; i < 4; ++i) d->seg_quant[i] = br_flag(br) ? br_signed_value(br, 7) : 0;
            for (i = 0; i < 4; ++i) d->seg_filter[i] = br_flag(br) ? br_signed_value(br, 6) : 0;
        }
        if (d->update_map)
            for (i = 0; i < 3; ++i) d->seg_probs[i] = br_flag(br) ? (uint8_t)br_value(br, 8) : 255u;
    }

    /* filter header */
    d->simple = br_flag(br);
    d->level = (int)br_value(br, 6);
    d->sharpness = (int)br_value(br, 3);
    d->use_lf_delta = br_flag(br);
    memset(d->ref_lf_delta, 0, sizeof(d->ref_lf_delta));
    memset(d->mode_lf_delta, 0, sizeof(d->mode_lf_delta));
    if (d->use_lf_delta && br_flag(br)) {
        for (i = 0; i < 4; ++i) if (br_flag(br)) d->ref_lf_delta[i] = br_signed_value(br, 6);
        for (i = 0; i < 4; ++i) if (br_flag(br)) d->mode_lf_delta[i] = br_signed_value(br, 6);
    }
    d->filter_type = (d->level == 0) ? 0 : d->simple ? 1 : 2;
    if (br->eof) { SETERR(d, "VP8 header truncated"); return 0; }

    /* token partitions */
    {
        const uint8_t *sz = first + part_len;
        const uint8_t *buf_end = buf + size;
        size_t size_left = size - part_len;
        int last;
        const uint8_t *pstart;
        d->num_parts = 1 << br_value(br, 2);
        last = d->num_parts - 1;
        if (size_left < (size_t)(3 * last)) { SETERR(d, "VP8 partitions truncated"); return 0; }
        pstart = sz + 3 * last;
        size_left -= (size_t)(3 * last);
        for (i = 0; i < last; ++i) {
            size_t psize = (size_t)sz[0] | ((size_t)sz[1] << 8) | ((size_t)sz[2] << 16);
            if (psize > size_left) psize = size_left;
            br_init(&d->parts[i], pstart, psize);
            pstart += psize; size_left -= psize; sz += 3;
        }
        br_init(&d->parts[last], pstart, size_left);
        if (pstart >= buf_end) { SETERR(d, "VP8 token partition missing"); return 0; }
    }

    /* quantisers */
    base_q0 = (int)br_value(br, 7);
    dqy1_dc = br_flag(br) ? br_signed_value(br, 4) : 0;
    dqy2_dc = br_flag(br) ? br_signed_value(br, 4) : 0;
    dqy2_ac = br_flag(br) ? br_signed_value(br, 4) : 0;
    dquv_dc = br_flag(br) ? br_signed_value(br, 4) : 0;
    dquv_ac = br_flag(br) ? br_signed_value(br, 4) : 0;
    for (i = 0; i < 4; ++i) {
        int q;
        if (d->use_segment) {
            q = d->seg_quant[i];
            if (!d->absolute_delta) q += base_q0;
        } else {
            if (i > 0) { d->dqm[i] = d->dqm[0]; continue; }
            q = base_q0;
        }
        d->dqm[i].y1[0] = vp8_dc_table[clip_i(q + dqy1_dc, 127)];
        d->dqm[i].y1[1] = vp8_ac_table[clip_i(q, 127)];
        d->dqm[i].y2[0] = vp8_dc_table[clip_i(q + dqy2_dc, 127)] * 2;
        d->dqm[i].y2[1] = (vp8_ac_table[clip_i(q + dqy2_ac, 127)] * 101581) >> 16;
        if (d->dqm[i].y2[1] < 8) d->dqm[i].y2[1] = 8;
        d->dqm[i].uv[0] = vp8_dc_table[clip_i(q + dquv_dc, 117)];
        d->dqm[i].uv[1] = vp8_ac_table[clip_i(q + dquv_ac, 127)];
    }

    br_flag(br);  /* refresh entropy probs: irrelevant for a single key frame */

    /* coefficient probabilities */
    for (t = 0; t < 4; ++t)
        for (b = 0; b < 8; ++b)
            for (c = 0; c < 3; ++c)
                for (p = 0; p < 11; ++p) {
                    int idx = ((t * 8 + b) * 3 + c) * 11 + p;
                    d->probas[t][b][c][p] = br_bit(br, vp8_coeff_update_probs[idx])
                                                ? (uint8_t)br_value(br, 8)
                                                : vp8_coeff_default_probs[idx];
                }
    for (t = 0; t < 4; ++t)
        for (b = 0; b < 17; ++b) d->bands[t][b] = &d->probas[t][kBands[b]];
    d->use_skip_proba = br_flag(br);
    d->skip_p = d->use_skip_proba ? (int)br_value(br, 8) : 0;
    if (br->eof) { SETERR(d, "VP8 header truncated"); return 0; }

    /* loop filter strengths per segment / mode */
    if (d->filter_type > 0) {
        int s, i4;
        for (s = 0; s < 4; ++s) {
            int base_level;
            if (d->use_segment) {
                base_level = d->seg_filter[s];
                if (!d->absolute_delta) base_level += d->level;
            } else {
                base_level = d->level;
            }
            for (i4 = 0; i4 <= 1; ++i4) {
                FInfo *info = &d->fstr[s][i4];
                int level = base_level;
                if (d->use_lf_delta) {
                    level += d->ref_lf_delta[0];
                    if (i4) level += d->mode_lf_delta[0];
                }
                level = level < 0 ? 0 : level > 63 ? 63 : level;
                if (level > 0) {
                    int ilevel = level;
                    if (d->sharpness > 0) {
                        ilevel >>= (d->sharpness > 4) ? 2 : 1;
                        if (ilevel > 9 - d->sharpness) ilevel = 9 - d->sharpness;
                    }
                    if (ilevel < 1) ilevel = 1;
                    info->ilevel = (uint8_t)ilevel;
                    info->limit = (uint8_t)(2 * level + ilevel);
                    info->hev = (uint8_t)(level >= 40 ? 2 : level >= 15 ? 1 : 0);
                } else {
                    info->limit = 0;
                    info->ilevel = info->hev = 0;
                }
                info->inner = (uint8_t)i4;
            }
        }
    }
    return 1;
}

/* ------------------------------------------------------ coefficient tokens */

static int get_large_value(Br *br, const uint8_t *p) {
    int v;
    if (!br_bit(br, p[3])) {
        if (!br_bit(br, p[4])) v = 2;
        else v = 3 + br_bit(br, p[5]);
    } else {
        if (!br_bit(br, p[6])) {
            if (!br_bit(br, p[7])) {
                v = 5 + br_bit(br, 159);
            } else {
                v = 7 + 2 * br_bit(br, 165);
                v += br_bit(br, 145);
            }
        } else {
            const uint8_t *tab;
            int bit1 = br_bit(br, p[8]);
            int bit0 = br_bit(br, p[9 + bit1]);
            int cat = 2 * bit1 + bit0;
            v = 0;
            for (tab = kCat3456[cat]; *tab; ++tab) v += v + br_bit(br, *tab);
            v += 3 + (8 << cat);
        }
    }
    return v;
}

/* Returns the index after the last non-zero coefficient (0 = none). */
static int get_coeffs(Br *br, const Band *const *prob, int ctx, const int *dq,
                      int n, int16_t *out) {
    const uint8_t *p = (*prob[n])[ctx];
    for (; n < 16; ++n) {
        if (!br_bit(br, p[0])) return n;
        while (!br_bit(br, p[1])) {
            p = (*prob[++n])[0];
            if (n == 16) return 16;
        }
        {
            const Band *pn = prob[n + 1];
            int v;
            if (!br_bit(br, p[2])) {
                v = 1;
                p = (*pn)[1];
            } else {
                v = get_large_value(br, p);
                p = (*pn)[2];
            }
            if (br_bit(br, 0x80)) v = -v;
            out[kZigzag[n]] = (int16_t)(v * dq[n > 0]);
        }
    }
    return 16;
}

static inline int nz_code(int nz, int dc_nz) {
    return nz > 3 ? 3 : nz > 1 ? 2 : dc_nz;
}

static void transform_wht(const int16_t *in, int16_t *out) {
    int tmp[16], i;
    for (i = 0; i < 4; ++i) {
        int a0 = in[0 + i] + in[12 + i];
        int a1 = in[4 + i] + in[8 + i];
        int a2 = in[4 + i] - in[8 + i];
        int a3 = in[0 + i] - in[12 + i];
        tmp[0 + i] = a0 + a1;
        tmp[8 + i] = a0 - a1;
        tmp[4 + i] = a3 + a2;
        tmp[12 + i] = a3 - a2;
    }
    for (i = 0; i < 4; ++i) {
        int dc = tmp[0 + i * 4] + 3;
        int a0 = dc + tmp[3 + i * 4];
        int a1 = tmp[1 + i * 4] + tmp[2 + i * 4];
        int a2 = tmp[1 + i * 4] - tmp[2 + i * 4];
        int a3 = dc - tmp[3 + i * 4];
        out[0] = (int16_t)((a0 + a1) >> 3);
        out[16] = (int16_t)((a3 + a2) >> 3);
        out[32] = (int16_t)((a0 - a1) >> 3);
        out[48] = (int16_t)((a3 - a2) >> 3);
        out += 64;
    }
}

/* Parses all coefficients of one macroblock. Fills d->coeffs (zeroed first)
 * and nzc[24] (0 empty, 1 DC only, 2 up to 3 coeffs, 3 full). Returns 1 if the
 * macroblock has no non-zero coefficient at all. */
static int parse_residuals(Dec *d, Br *br, int mbx, int is_i4x4, int segment, uint8_t *nzc) {
    const Dq *q = &d->dqm[segment];
    int16_t *dst = d->coeffs;
    uint8_t *top = &d->nz_t[mbx];
    uint8_t tnz, lnz;
    uint8_t out_t_nz, out_l_nz;
    int first, x, y, ch, any = 0, k = 0;
    const Band *const *ac_proba;

    memset(dst, 0, 384 * sizeof(int16_t));
    if (!is_i4x4) {
        int16_t dc[16] = {0};
        int ctx = d->nz_dc_t[mbx] + d->nz_dc_l;
        int nz = get_coeffs(br, d->bands[1], ctx, q->y2, 0, dc);
        d->nz_dc_t[mbx] = d->nz_dc_l = (uint8_t)(nz > 0);
        if (nz > 1) {
            transform_wht(dc, dst);
        } else {
            int dc0 = (dc[0] + 3) >> 3, i;
            for (i = 0; i < 16 * 16; i += 16) dst[i] = (int16_t)dc0;
        }
        first = 1;
        ac_proba = d->bands[0];
    } else {
        first = 0;
        ac_proba = d->bands[3];
    }

    tnz = (uint8_t)(*top & 0x0f);
    lnz = (uint8_t)(d->nz_l & 0x0f);
    for (y = 0; y < 4; ++y) {
        int l = lnz & 1;
        for (x = 0; x < 4; ++x) {
            int ctx = l + (tnz & 1);
            int nz = get_coeffs(br, ac_proba, ctx, q->y1, first, dst);
            int code = nz_code(nz, dst[0] != 0);
            l = nz > first;
            tnz = (uint8_t)((tnz >> 1) | (l << 7));
            nzc[k++] = (uint8_t)code;
            any |= code;
            dst += 16;
        }
        tnz >>= 4;
        lnz = (uint8_t)((lnz >> 1) | (l << 7));
    }
    out_t_nz = tnz;
    out_l_nz = (uint8_t)(lnz >> 4);

    for (ch = 0; ch < 4; ch += 2) {
        tnz = (uint8_t)(*top >> (4 + ch));
        lnz = (uint8_t)(d->nz_l >> (4 + ch));
        for (y = 0; y < 2; ++y) {
            int l = lnz & 1;
            for (x = 0; x < 2; ++x) {
                int ctx = l + (tnz & 1);
                int nz = get_coeffs(br, d->bands[2], ctx, q->uv, 0, dst);
                int code = nz_code(nz, dst[0] != 0);
                l = nz > 0;
                tnz = (uint8_t)((tnz >> 1) | (l << 3));
                nzc[k++] = (uint8_t)code;
                any |= code;
                dst += 16;
            }
            tnz >>= 2;
            lnz = (uint8_t)((lnz >> 1) | (l << 5));
        }
        out_t_nz |= (uint8_t)((tnz << 4) << ch);
        out_l_nz |= (uint8_t)((lnz & 0xf0) << ch);
    }
    *top = out_t_nz;
    d->nz_l = out_l_nz;
    return !any;
}

/* --------------------------------------------------- intra mode parsing */

typedef struct {
    int is_i4x4, segment, skip, uvmode;
    uint8_t imodes[16];
} MbInfo;

static void parse_intra_mode(Dec *d, int mbx, MbInfo *mb) {
    Br *br = &d->br;
    uint8_t *top = d->intra_t + 4 * mbx;
    uint8_t *left = d->intra_l;

    if (d->update_map) {
        mb->segment = !br_bit(br, d->seg_probs[0]) ? br_bit(br, d->seg_probs[1])
                                                   : br_bit(br, d->seg_probs[2]) + 2;
    } else {
        mb->segment = 0;
    }
    mb->skip = d->use_skip_proba ? br_bit(br, d->skip_p) : 0;

    mb->is_i4x4 = !br_bit(br, 145);
    if (!mb->is_i4x4) {
        int ymode = br_bit(br, 156) ? (br_bit(br, 128) ? B_TM : B_HE)
                                    : (br_bit(br, 163) ? B_VE : B_DC);
        mb->imodes[0] = (uint8_t)ymode;
        memset(top, ymode, 4);
        memset(left, ymode, 4);
    } else {
        uint8_t *modes = mb->imodes;
        int y, x;
        for (y = 0; y < 4; ++y) {
            int ymode = left[y];
            for (x = 0; x < 4; ++x) {
                const uint8_t *prob = &vp8_bmodes_probs[(top[x] * 10 + ymode) * 9];
                int i = kYModesIntra4[br_bit(br, prob[0])];
                while (i > 0) i = kYModesIntra4[2 * i + br_bit(br, prob[i])];
                ymode = -i;
                top[x] = (uint8_t)ymode;
            }
            memcpy(modes, top, 4);
            modes += 4;
            left[y] = (uint8_t)ymode;
        }
    }
    mb->uvmode = !br_bit(br, 142) ? B_DC
               : !br_bit(br, 114) ? B_VE
               : br_bit(br, 183) ? B_TM : B_HE;
}

/* ------------------------------------------------------------ prediction */

#define DST(x, y) dst[(x) + (y) * BPS]
#define AVG3(a, b, c) ((uint8_t)(((a) + 2 * (b) + (c) + 2) >> 2))
#define AVG2(a, b) (((a) + (b) + 1) >> 1)

static inline void put32(uint8_t *p, uint32_t v) { *(uint32_t *)p = v; }
static inline uint32_t get32(const uint8_t *p) { return *(const uint32_t *)p; }

static void pred4_dc(uint8_t *dst) {
    uint32_t dc = 4;
    int i;
    for (i = 0; i < 4; ++i) dc += dst[i - BPS] + dst[-1 + i * BPS];
    dc = (dc >> 3) * 0x01010101u;
    for (i = 0; i < 4; ++i) put32(dst + i * BPS, dc);
}
static void pred4_tm(uint8_t *dst) {
    const uint8_t *top = dst - BPS;
    int tl = top[-1], x, y;
    for (y = 0; y < 4; ++y) {
        int base = dst[-1 + y * BPS] - tl;
        for (x = 0; x < 4; ++x) dst[x + y * BPS] = CLIP1(top[x] + base);
    }
}
static void pred4_ve(uint8_t *dst) {
    const uint8_t *top = dst - BPS;
    uint32_t v = (uint32_t)AVG3(top[-1], top[0], top[1]) |
                 ((uint32_t)AVG3(top[0], top[1], top[2]) << 8) |
                 ((uint32_t)AVG3(top[1], top[2], top[3]) << 16) |
                 ((uint32_t)AVG3(top[2], top[3], top[4]) << 24);
    /* little-endian build: byte 0 is the leftmost pixel */
    int i;
    for (i = 0; i < 4; ++i) put32(dst + i * BPS, v);
}
static void pred4_he(uint8_t *dst) {
    int A = dst[-1 - BPS], B = dst[-1], C = dst[-1 + BPS], D = dst[-1 + 2 * BPS], E = dst[-1 + 3 * BPS];
    put32(dst + 0 * BPS, 0x01010101u * AVG3(A, B, C));
    put32(dst + 1 * BPS, 0x01010101u * AVG3(B, C, D));
    put32(dst + 2 * BPS, 0x01010101u * AVG3(C, D, E));
    put32(dst + 3 * BPS, 0x01010101u * AVG3(D, E, E));
}
static void pred4_rd(uint8_t *dst) {
    int I = dst[-1 + 0 * BPS], J = dst[-1 + 1 * BPS], K = dst[-1 + 2 * BPS], L = dst[-1 + 3 * BPS];
    int X = dst[-1 - BPS], A = dst[0 - BPS], B = dst[1 - BPS], C = dst[2 - BPS], D = dst[3 - BPS];
    DST(0, 3) = AVG3(J, K, L);
    DST(1, 3) = DST(0, 2) = AVG3(I, J, K);
    DST(2, 3) = DST(1, 2) = DST(0, 1) = AVG3(X, I, J);
    DST(3, 3) = DST(2, 2) = DST(1, 1) = DST(0, 0) = AVG3(A, X, I);
    DST(3, 2) = DST(2, 1) = DST(1, 0) = AVG3(B, A, X);
    DST(3, 1) = DST(2, 0) = AVG3(C, B, A);
    DST(3, 0) = AVG3(D, C, B);
}
static void pred4_vr(uint8_t *dst) {
    int I = dst[-1 + 0 * BPS], J = dst[-1 + 1 * BPS], K = dst[-1 + 2 * BPS];
    int X = dst[-1 - BPS], A = dst[0 - BPS], B = dst[1 - BPS], C = dst[2 - BPS], D = dst[3 - BPS];
    DST(0, 0) = DST(1, 2) = AVG2(X, A);
    DST(1, 0) = DST(2, 2) = AVG2(A, B);
    DST(2, 0) = DST(3, 2) = AVG2(B, C);
    DST(3, 0) = AVG2(C, D);
    DST(0, 3) = AVG3(K, J, I);
    DST(0, 2) = AVG3(J, I, X);
    DST(0, 1) = DST(1, 3) = AVG3(I, X, A);
    DST(1, 1) = DST(2, 3) = AVG3(X, A, B);
    DST(2, 1) = DST(3, 3) = AVG3(A, B, C);
    DST(3, 1) = AVG3(B, C, D);
}
static void pred4_ld(uint8_t *dst) {
    int A = dst[0 - BPS], B = dst[1 - BPS], C = dst[2 - BPS], D = dst[3 - BPS];
    int E = dst[4 - BPS], F = dst[5 - BPS], G = dst[6 - BPS], H = dst[7 - BPS];
    DST(0, 0) = AVG3(A, B, C);
    DST(1, 0) = DST(0, 1) = AVG3(B, C, D);
    DST(2, 0) = DST(1, 1) = DST(0, 2) = AVG3(C, D, E);
    DST(3, 0) = DST(2, 1) = DST(1, 2) = DST(0, 3) = AVG3(D, E, F);
    DST(3, 1) = DST(2, 2) = DST(1, 3) = AVG3(E, F, G);
    DST(3, 2) = DST(2, 3) = AVG3(F, G, H);
    DST(3, 3) = AVG3(G, H, H);
}
static void pred4_vl(uint8_t *dst) {
    int A = dst[0 - BPS], B = dst[1 - BPS], C = dst[2 - BPS], D = dst[3 - BPS];
    int E = dst[4 - BPS], F = dst[5 - BPS], G = dst[6 - BPS], H = dst[7 - BPS];
    DST(0, 0) = AVG2(A, B);
    DST(1, 0) = DST(0, 2) = AVG2(B, C);
    DST(2, 0) = DST(1, 2) = AVG2(C, D);
    DST(3, 0) = DST(2, 2) = AVG2(D, E);
    DST(0, 1) = AVG3(A, B, C);
    DST(1, 1) = DST(0, 3) = AVG3(B, C, D);
    DST(2, 1) = DST(1, 3) = AVG3(C, D, E);
    DST(3, 1) = DST(2, 3) = AVG3(D, E, F);
    DST(3, 2) = AVG3(E, F, G);
    DST(3, 3) = AVG3(F, G, H);
}
static void pred4_hd(uint8_t *dst) {
    int I = dst[-1 + 0 * BPS], J = dst[-1 + 1 * BPS], K = dst[-1 + 2 * BPS], L = dst[-1 + 3 * BPS];
    int X = dst[-1 - BPS], A = dst[0 - BPS], B = dst[1 - BPS], C = dst[2 - BPS];
    DST(0, 0) = DST(2, 1) = AVG2(I, X);
    DST(0, 1) = DST(2, 2) = AVG2(J, I);
    DST(0, 2) = DST(2, 3) = AVG2(K, J);
    DST(0, 3) = AVG2(L, K);
    DST(3, 0) = AVG3(A, B, C);
    DST(2, 0) = AVG3(X, A, B);
    DST(1, 0) = DST(3, 1) = AVG3(I, X, A);
    DST(1, 1) = DST(3, 2) = AVG3(J, I, X);
    DST(1, 2) = DST(3, 3) = AVG3(K, J, I);
    DST(1, 3) = AVG3(L, K, J);
}
static void pred4_hu(uint8_t *dst) {
    int I = dst[-1 + 0 * BPS], J = dst[-1 + 1 * BPS], K = dst[-1 + 2 * BPS], L = dst[-1 + 3 * BPS];
    DST(0, 0) = AVG2(I, J);
    DST(2, 0) = DST(0, 1) = AVG2(J, K);
    DST(2, 1) = DST(0, 2) = AVG2(K, L);
    DST(1, 0) = AVG3(I, J, K);
    DST(3, 0) = DST(1, 1) = AVG3(J, K, L);
    DST(3, 1) = DST(1, 2) = AVG3(K, L, L);
    DST(3, 2) = DST(2, 2) = DST(0, 3) = DST(1, 3) = DST(2, 3) = DST(3, 3) = L;
}

typedef void (*Pred4Fn)(uint8_t *);
static const Pred4Fn kPred4[10] = {pred4_dc, pred4_tm, pred4_ve, pred4_he, pred4_rd,
                                   pred4_vr, pred4_ld, pred4_vl, pred4_hd, pred4_hu};

static void fill_block(uint8_t *dst, int size, uint8_t v) {
    uint32_t w = 0x01010101u * v;
    int j, i;
    for (j = 0; j < size; ++j)
        for (i = 0; i < size; i += 4) put32(dst + j * BPS + i, w);
}

/* 16x16 luma (size 16) and 8x8 chroma (size 8) whole-block predictors */
static void pred_block(uint8_t *dst, int size, int mode, int mbx, int mby) {
    int j, i;
    const uint8_t *top = dst - BPS;
    switch (mode) {
    case B_DC: {
        int shift = size == 16 ? 3 : 2;
        if (mbx == 0 && mby == 0) { fill_block(dst, size, 0x80); return; }
        {
            uint32_t sum = 0;
            int div_shift;
            if (mby > 0) for (i = 0; i < size; ++i) sum += top[i];
            if (mbx > 0) for (j = 0; j < size; ++j) sum += dst[j * BPS - 1];
            div_shift = shift + 1 + ((mby > 0 && mbx > 0) ? 1 : 0);  /* 16:4|5  8:3|4 */
            sum += 1u << (div_shift - 1);
            fill_block(dst, size, (uint8_t)(sum >> div_shift));
        }
        return;
    }
    case B_VE:
        for (j = 0; j < size; ++j) memcpy(dst + j * BPS, top, (size_t)size);
        return;
    case B_HE:
        for (j = 0; j < size; ++j) {
            uint32_t w = 0x01010101u * dst[j * BPS - 1];
            for (i = 0; i < size; i += 4) put32(dst + j * BPS + i, w);
        }
        return;
    default: { /* TM */
        int tl = top[-1];
        for (j = 0; j < size; ++j) {
            int base = dst[j * BPS - 1] - tl;
            for (i = 0; i < size; ++i) dst[j * BPS + i] = CLIP1(top[i] + base);
        }
        return;
    }
    }
}

/* ------------------------------------------------------------- transforms */

#define MUL1(a) ((((a) * 20091) >> 16) + (a))
#define MUL2(a) (((a) * 35468) >> 16)
static inline int clip8(int v) { return (v & ~255) ? (v < 0 ? 0 : 255) : v; }
#define STORE(x, y, v) dst[(x) + (y) * BPS] = (uint8_t)clip8(dst[(x) + (y) * BPS] + ((v) >> 3))

static void transform_one(const int16_t *in, uint8_t *dst) {
    int C[16], *tmp = C, i;
    for (i = 0; i < 4; ++i) {
        int a = in[0] + in[8];
        int b = in[0] - in[8];
        int c = MUL2(in[4]) - MUL1(in[12]);
        int dd = MUL1(in[4]) + MUL2(in[12]);
        tmp[0] = a + dd;
        tmp[1] = b + c;
        tmp[2] = b - c;
        tmp[3] = a - dd;
        tmp += 4;
        in++;
    }
    tmp = C;
    for (i = 0; i < 4; ++i) {
        int dc = tmp[0] + 4;
        int a = dc + tmp[8];
        int b = dc - tmp[8];
        int c = MUL2(tmp[4]) - MUL1(tmp[12]);
        int dd = MUL1(tmp[4]) + MUL2(tmp[12]);
        STORE(0, 0, a + dd);
        STORE(1, 0, b + c);
        STORE(2, 0, b - c);
        STORE(3, 0, a - dd);
        tmp++;
        dst += BPS;
    }
}

static void transform_dc(const int16_t *in, uint8_t *dst) {
    int dc = (in[0] + 4) >> 3, i, j;
    for (j = 0; j < 4; ++j)
        for (i = 0; i < 4; ++i) dst[i + j * BPS] = (uint8_t)clip8(dst[i + j * BPS] + dc);
}

static void transform_ac3(const int16_t *in, uint8_t *dst) {
    int a = in[0] + 4;
    int c4 = MUL2(in[4]), d4 = MUL1(in[4]);
    int c1 = MUL2(in[1]), d1 = MUL1(in[1]);
#define STORE2(y, dc, dd, cc) do { int DCv = (dc); \
    STORE(0, y, DCv + (dd)); STORE(1, y, DCv + (cc)); \
    STORE(2, y, DCv - (cc)); STORE(3, y, DCv - (dd)); } while (0)
    STORE2(0, a + d4, d1, c1);
    STORE2(1, a + c4, d1, c1);
    STORE2(2, a - c4, d1, c1);
    STORE2(3, a - d4, d1, c1);
#undef STORE2
}

static inline void do_transform(int code, const int16_t *in, uint8_t *dst) {
    switch (code) {
    case 3: transform_one(in, dst); break;
    case 2: transform_ac3(in, dst); break;
    case 1: transform_dc(in, dst); break;
    default: break;
    }
}

static const uint16_t kScan[16] = {
    0 + 0 * BPS, 4 + 0 * BPS, 8 + 0 * BPS, 12 + 0 * BPS,
    0 + 4 * BPS, 4 + 4 * BPS, 8 + 4 * BPS, 12 + 4 * BPS,
    0 + 8 * BPS, 4 + 8 * BPS, 8 + 8 * BPS, 12 + 8 * BPS,
    0 + 12 * BPS, 4 + 12 * BPS, 8 + 12 * BPS, 12 + 12 * BPS};

/* ----------------------------------------------------------- loop filter */

static inline void filter2(uint8_t *p, int step) {
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    int a = 3 * (q0 - p0) + SCLIP1(p1 - q1);
    int a1 = SCLIP2((a + 4) >> 3);
    int a2 = SCLIP2((a + 3) >> 3);
    p[-step] = CLIP1(p0 + a2);
    p[0] = CLIP1(q0 - a1);
}
static inline void filter4(uint8_t *p, int step) {
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    int a = 3 * (q0 - p0);
    int a1 = SCLIP2((a + 4) >> 3);
    int a2 = SCLIP2((a + 3) >> 3);
    int a3 = (a1 + 1) >> 1;
    p[-2 * step] = CLIP1(p1 + a3);
    p[-step] = CLIP1(p0 + a2);
    p[0] = CLIP1(q0 - a1);
    p[step] = CLIP1(q1 - a3);
}
static inline void filter6(uint8_t *p, int step) {
    int p2 = p[-3 * step], p1 = p[-2 * step], p0 = p[-step];
    int q0 = p[0], q1 = p[step], q2 = p[2 * step];
    int a = SCLIP1(3 * (q0 - p0) + SCLIP1(p1 - q1));
    int a1 = (27 * a + 63) >> 7;
    int a2 = (18 * a + 63) >> 7;
    int a3 = (9 * a + 63) >> 7;
    p[-3 * step] = CLIP1(p2 + a3);
    p[-2 * step] = CLIP1(p1 + a2);
    p[-step] = CLIP1(p0 + a1);
    p[0] = CLIP1(q0 - a1);
    p[step] = CLIP1(q1 - a2);
    p[2 * step] = CLIP1(q2 - a3);
}
static inline int hev(const uint8_t *p, int step, int thresh) {
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    return ABS0(p1 - p0) > thresh || ABS0(q1 - q0) > thresh;
}
static inline int needs_filter(const uint8_t *p, int step, int t) {
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    return 4 * ABS0(p0 - q0) + ABS0(p1 - q1) <= t;
}
static inline int needs_filter2(const uint8_t *p, int step, int t, int it) {
    int p3 = p[-4 * step], p2 = p[-3 * step], p1 = p[-2 * step], p0 = p[-step];
    int q0 = p[0], q1 = p[step], q2 = p[2 * step], q3 = p[3 * step];
    if (4 * ABS0(p0 - q0) + ABS0(p1 - q1) > t) return 0;
    return ABS0(p3 - p2) <= it && ABS0(p2 - p1) <= it && ABS0(p1 - p0) <= it &&
           ABS0(q3 - q2) <= it && ABS0(q2 - q1) <= it && ABS0(q1 - q0) <= it;
}

static void simple_loop(uint8_t *p, int hstride, int vstride, int thresh) {
    int t2 = 2 * thresh + 1, i;
    for (i = 0; i < 16; ++i, p += vstride)
        if (needs_filter(p, hstride, t2)) filter2(p, hstride);
}
static void loop26(uint8_t *p, int hstride, int vstride, int size, int thresh, int ithresh, int hevt) {
    int t2 = 2 * thresh + 1;
    while (size-- > 0) {
        if (needs_filter2(p, hstride, t2, ithresh)) {
            if (hev(p, hstride, hevt)) filter2(p, hstride);
            else filter6(p, hstride);
        }
        p += vstride;
    }
}
static void loop24(uint8_t *p, int hstride, int vstride, int size, int thresh, int ithresh, int hevt) {
    int t2 = 2 * thresh + 1;
    while (size-- > 0) {
        if (needs_filter2(p, hstride, t2, ithresh)) {
            if (hev(p, hstride, hevt)) filter2(p, hstride);
            else filter4(p, hstride);
        }
        p += vstride;
    }
}

static void do_filter(const Dec *d, const Vp8Frame *f, int mbx, int mby, const FInfo *fi) {
    int limit = fi->limit, ilevel = fi->ilevel, hevt = fi->hev, k;
    int ys = f->y_stride, cs = f->uv_stride;
    uint8_t *y = f->y + (size_t)mby * 16 * ys + mbx * 16;
    uint8_t *u = f->u + (size_t)mby * 8 * cs + mbx * 8;
    uint8_t *v = f->v + (size_t)mby * 8 * cs + mbx * 8;
    if (limit == 0) return;
    if (d->filter_type == 1) {
        if (mbx > 0) simple_loop(y, 1, ys, limit + 4);
        if (fi->inner) for (k = 1; k <= 3; ++k) simple_loop(y + 4 * k, 1, ys, limit);
        if (mby > 0) simple_loop(y, ys, 1, limit + 4);
        if (fi->inner) for (k = 1; k <= 3; ++k) simple_loop(y + 4 * k * ys, ys, 1, limit);
    } else {
        if (mbx > 0) {
            loop26(y, 1, ys, 16, limit + 4, ilevel, hevt);
            loop26(u, 1, cs, 8, limit + 4, ilevel, hevt);
            loop26(v, 1, cs, 8, limit + 4, ilevel, hevt);
        }
        if (fi->inner) {
            for (k = 1; k <= 3; ++k) loop24(y + 4 * k, 1, ys, 16, limit, ilevel, hevt);
            loop24(u + 4, 1, cs, 8, limit, ilevel, hevt);
            loop24(v + 4, 1, cs, 8, limit, ilevel, hevt);
        }
        if (mby > 0) {
            loop26(y, ys, 1, 16, limit + 4, ilevel, hevt);
            loop26(u, cs, 1, 8, limit + 4, ilevel, hevt);
            loop26(v, cs, 1, 8, limit + 4, ilevel, hevt);
        }
        if (fi->inner) {
            for (k = 1; k <= 3; ++k) loop24(y + 4 * k * ys, ys, 1, 16, limit, ilevel, hevt);
            loop24(u + 4 * cs, cs, 1, 8, limit, ilevel, hevt);
            loop24(v + 4 * cs, cs, 1, 8, limit, ilevel, hevt);
        }
    }
}

/* ------------------------------------------------------------ main decode */

static void reconstruct_mb(Dec *d, Vp8Frame *f, int mbx, int mby, const MbInfo *mb, const uint8_t *nzc) {
    uint8_t *yd = d->work + Y_OFF, *ud = d->work + U_OFF, *vd = d->work + V_OFF;
    const int16_t *coeffs = d->coeffs;
    uint8_t *ty = d->top_y + mbx * 16, *tu = d->top_u + mbx * 8, *tv = d->top_v + mbx * 8;
    int j, n;

    if (mbx > 0) {
        for (j = -1; j < 16; ++j) put32(yd + j * BPS - 4, get32(yd + j * BPS + 12));
        for (j = -1; j < 8; ++j) {
            put32(ud + j * BPS - 4, get32(ud + j * BPS + 4));
            put32(vd + j * BPS - 4, get32(vd + j * BPS + 4));
        }
    }
    if (mby > 0) {
        memcpy(yd - BPS, ty, 16);
        memcpy(ud - BPS, tu, 8);
        memcpy(vd - BPS, tv, 8);
    }

    if (mb->is_i4x4) {
        uint32_t *top_right = (uint32_t *)(yd - BPS + 16);
        if (mby > 0) {
            if (mbx >= d->mb_w - 1) {
                memset(top_right, ty[15], 4);
            } else {
                memcpy(top_right, ty + 16, 4);
            }
        }
        top_right[BPS] = top_right[2 * BPS] = top_right[3 * BPS] = top_right[0];
        for (n = 0; n < 16; ++n) {
            uint8_t *dst = yd + kScan[n];
            kPred4[mb->imodes[n]](dst);
            do_transform(nzc[n], coeffs + n * 16, dst);
        }
    } else {
        pred_block(yd, 16, mb->imodes[0], mbx, mby);
        for (n = 0; n < 16; ++n)
            if (nzc[n]) do_transform(nzc[n], coeffs + n * 16, yd + kScan[n]);
    }
    pred_block(ud, 8, mb->uvmode, mbx, mby);
    pred_block(vd, 8, mb->uvmode, mbx, mby);
    for (n = 0; n < 4; ++n) {
        int off = (n & 1) * 4 + (n >> 1) * 4 * BPS;
        if (nzc[16 + n]) do_transform(nzc[16 + n], coeffs + (16 + n) * 16, ud + off);
        if (nzc[20 + n]) do_transform(nzc[20 + n], coeffs + (20 + n) * 16, vd + off);
    }

    if (mby < d->mb_h - 1) {
        memcpy(ty, yd + 15 * BPS, 16);
        memcpy(tu, ud + 7 * BPS, 8);
        memcpy(tv, vd + 7 * BPS, 8);
    }

    {
        uint8_t *py = f->y + (size_t)mby * 16 * f->y_stride + mbx * 16;
        uint8_t *pu = f->u + (size_t)mby * 8 * f->uv_stride + mbx * 8;
        uint8_t *pv = f->v + (size_t)mby * 8 * f->uv_stride + mbx * 8;
        for (j = 0; j < 16; ++j) {
            const uint8_t *s = yd + j * BPS;
            uint8_t *t = py + (size_t)j * f->y_stride;
            put32(t, get32(s)); put32(t + 4, get32(s + 4));
            put32(t + 8, get32(s + 8)); put32(t + 12, get32(s + 12));
        }
        for (j = 0; j < 8; ++j) {
            const uint8_t *su = ud + j * BPS, *sv = vd + j * BPS;
            uint8_t *tu2 = pu + (size_t)j * f->uv_stride, *tv2 = pv + (size_t)j * f->uv_stride;
            put32(tu2, get32(su)); put32(tu2 + 4, get32(su + 4));
            put32(tv2, get32(sv)); put32(tv2 + 4, get32(sv + 4));
        }
    }
}

int vp8f_decode_arena(const uint8_t *vp8, size_t size, int skip_loop_filter, Vp8Frame *out,
                      void *arena, size_t arena_size, const char **err_out) {
    Dec *d;
    Bump bump_store, *bump = NULL;
    int mbx, mby, ok = 0;
    size_t y_bytes, uv_bytes, scratch_bytes;
    uint8_t *p;

    static const char *const alloc_err = "VP8 decoder state allocation failed";
    memset(out, 0, sizeof(*out));
    /* init_tables() writes globals; callers that run this on the Media Engine
     * must have called vp8f_prepare() on the main CPU first. */
    init_tables();
    if (arena) { bump_init(&bump_store, arena, arena_size); bump = &bump_store; }
    d = (Dec *)bump_alloc(bump, sizeof(Dec));
    if (!d) { if (err_out) *err_out = alloc_err; return 0; }
    memset(d, 0, sizeof(Dec));
    d->bump = bump;
    if (!parse_headers(d, vp8, size)) goto done;
    if (skip_loop_filter) d->filter_type = 0;

    out->width = d->width;
    out->height = d->height;
    out->mb_w = d->mb_w;
    out->mb_h = d->mb_h;
    out->y_stride = d->mb_w * 16;
    out->uv_stride = d->mb_w * 8;
    y_bytes = (size_t)out->y_stride * (size_t)d->mb_h * 16;
    uv_bytes = (size_t)out->uv_stride * (size_t)d->mb_h * 8;
    out->mem = bump_alloc(bump, y_bytes + 2 * uv_bytes + 16);
    if (!out->mem) {
        SETERR(d, "VP8 frame allocation failed");
        goto done;
    }
    p = (uint8_t *)(((uintptr_t)out->mem + 15) & ~(uintptr_t)15);
    out->y = p;
    out->u = p + y_bytes;
    out->v = out->u + uv_bytes;

    scratch_bytes = (size_t)d->mb_w * (4 + 1 + 1 + 16 + 8 + 8) + sizeof(FInfo) * (size_t)d->mb_w +
                    384 * sizeof(int16_t) + WORK_SIZE + 64;
    d->scratch = bump_alloc(bump, scratch_bytes);
    if (d->scratch) memset(d->scratch, 0, scratch_bytes);
    if (!d->scratch) {
        SETERR(d, "VP8 scratch allocation failed");
        goto done;
    }
    p = (uint8_t *)(((uintptr_t)d->scratch + 15) & ~(uintptr_t)15);
    d->work = p;                         p += WORK_SIZE;
    d->coeffs = (int16_t *)p;            p += 384 * sizeof(int16_t);
    d->finfo = (FInfo *)p;               p += sizeof(FInfo) * (size_t)d->mb_w;
    d->intra_t = p;                      p += 4 * (size_t)d->mb_w;
    d->nz_t = p;                         p += d->mb_w;
    d->nz_dc_t = p;                      p += d->mb_w;
    d->top_y = p;                        p += 16 * (size_t)d->mb_w;
    d->top_u = p;                        p += 8 * (size_t)d->mb_w;
    d->top_v = p;

    for (mby = 0; mby < d->mb_h; ++mby) {
        Br *token_br = &d->parts[mby & (d->num_parts - 1)];
        uint8_t *yd = d->work + Y_OFF, *ud = d->work + U_OFF, *vd = d->work + V_OFF;
        int j;

        d->intra_l[0] = d->intra_l[1] = d->intra_l[2] = d->intra_l[3] = B_DC;
        d->nz_l = 0;
        d->nz_dc_l = 0;

        for (j = 0; j < 16; ++j) yd[j * BPS - 1] = 129;
        for (j = 0; j < 8; ++j) { ud[j * BPS - 1] = 129; vd[j * BPS - 1] = 129; }
        if (mby > 0) {
            yd[-1 - BPS] = ud[-1 - BPS] = vd[-1 - BPS] = 129;
        } else {
            memset(yd - BPS - 1, 127, 16 + 4 + 1);
            memset(ud - BPS - 1, 127, 8 + 1);
            memset(vd - BPS - 1, 127, 8 + 1);
        }

        for (mbx = 0; mbx < d->mb_w; ++mbx) {
            MbInfo mb;
            uint8_t nzc[24];
            int skip;
            parse_intra_mode(d, mbx, &mb);
            if (d->br.eof) { SETERR(d, "VP8 first partition truncated"); goto done; }
            skip = d->use_skip_proba ? mb.skip : 0;
            if (!skip) {
                skip = parse_residuals(d, token_br, mbx, mb.is_i4x4, mb.segment, nzc);
                if (token_br->eof) { SETERR(d, "VP8 token partition truncated"); goto done; }
            } else {
                d->nz_t[mbx] = 0;
                d->nz_l = 0;
                if (!mb.is_i4x4) d->nz_dc_t[mbx] = d->nz_dc_l = 0;
                memset(nzc, 0, sizeof(nzc));
            }
            if (d->filter_type > 0) {
                FInfo *fi = &d->finfo[mbx];
                *fi = d->fstr[mb.segment][mb.is_i4x4];
                fi->inner = (uint8_t)(fi->inner | !skip);
            }
            reconstruct_mb(d, out, mbx, mby, &mb, nzc);
        }
        if (d->filter_type > 0)
            for (mbx = 0; mbx < d->mb_w; ++mbx) do_filter(d, out, mbx, mby, &d->finfo[mbx]);
    }
    ok = 1;

done:
    if (err_out) *err_out = d->err;
    if (!bump) {
        free(d->scratch);
        free(d);
        if (!ok) vp8f_free(out);
    } else if (!ok) {
        memset(out, 0, sizeof(*out));
    }
    return ok;
}

int vp8f_decode(const uint8_t *vp8, size_t size, int skip_loop_filter, Vp8Frame *out) {
    const char *err = NULL;
    int ok;
    g_err[0] = 0;
    ok = vp8f_decode_arena(vp8, size, skip_loop_filter, out, NULL, 0, &err);
    if (!ok) set_err(err ? err : "VP8 decode failed");
    return ok;
}

/* Upper bound of arena bytes vp8f_decode_arena() needs for a w x h image. */
size_t vp8f_arena_bytes(int w, int h) {
    size_t mbw = (size_t)((w + 15) >> 4), mbh = (size_t)((h + 15) >> 4);
    return sizeof(Dec) + 64 + mbw * mbh * 384 + 16 +
           mbw * (4 + 1 + 1 + 16 + 8 + 8) + sizeof(FInfo) * mbw + 384 * sizeof(int16_t) + WORK_SIZE + 256;
}

void vp8f_prepare(void) { init_tables(); }
int vp8f_tables_ready(void) { return g_tables_ready; }


void vp8f_free(Vp8Frame *f) {
    if (!f) return;
    free(f->mem);
    memset(f, 0, sizeof(*f));
}

/* ------------------------------------------------------------- container */

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int vp8f_webp_info(const uint8_t *data, size_t size, Vp8WebpInfo *info) {
    size_t pos = 12, riff_end;
    int found = 0;
    memset(info, 0, sizeof(*info));
    if (size < 20 || memcmp(data, "RIFF", 4) || memcmp(data + 8, "WEBP", 4)) return 0;
    riff_end = (size_t)rd_le32(data + 4) + 8;
    if (riff_end > size || riff_end < 20) riff_end = size;
    while (pos + 8 <= riff_end) {
        uint32_t tag = rd_le32(data + pos);
        size_t len = rd_le32(data + pos + 4);
        const uint8_t *body = data + pos + 8;
        if (len > riff_end - pos - 8) len = riff_end - pos - 8;
        if (tag == 0x20385056u) {            /* 'VP8 ' */
            info->vp8 = body;
            info->vp8_size = len;
            if (len >= 10 && body[3] == 0x9d && body[4] == 0x01 && body[5] == 0x2a) {
                info->width = (body[6] | (body[7] << 8)) & 0x3fff;
                info->height = (body[8] | (body[9] << 8)) & 0x3fff;
            }
            found = 1;
            break;
        } else if (tag == 0x4C385056u) {     /* 'VP8L' */
            info->lossless = 1;
            return 0;
        } else if (tag == 0x48504C41u) {     /* 'ALPH' */
            info->has_alpha = 1;
        } else if (tag == 0x58385056u) {     /* 'VP8X' */
            if (len >= 10) {
                if (body[0] & 0x02) info->animated = 1;
                if (body[0] & 0x10) info->has_alpha = 1;
            }
        } else if (tag == 0x4D494E41u || tag == 0x464D4E41u) { /* ANIM / ANMF */
            info->animated = 1;
        }
        pos += 8 + len + (len & 1);
    }
    return found;
}

/* ------------------------------------------------------------- conversion */

static inline uint32_t pack_rgb(int r, int g, int b) {
    return (uint32_t)YCLIP(r) | ((uint32_t)YCLIP(g) << 8) | ((uint32_t)YCLIP(b) << 16) | 0xFF000000u;
}

void vp8f_yuv444_row_to_native(const uint8_t *y, const uint8_t *u, const uint8_t *v,
                               uint32_t *dst, int w) {
    int x;
    init_tables();
    for (x = 0; x < w; ++x) {
        int uu = u[x], vv = v[x], yt = g_ky[y[x]];
        dst[x] = pack_rgb(yt + ((409 * vv) >> 8) - 223,
                          yt - ((100 * uu) >> 8) - ((208 * vv) >> 8) + 135,
                          yt + ((516 * uu) >> 8) - 277);
    }
}

void vp8f_to_native(const Vp8Frame *f, int y0, int y1, uint32_t *dst, int dst_stride) {
    int w = f->width, row;
    init_tables();
    for (row = y0; row < y1; ++row) {
        const uint8_t *yy = f->y + (size_t)row * f->y_stride;
        const uint8_t *uu = f->u + (size_t)(row >> 1) * f->uv_stride;
        const uint8_t *vv = f->v + (size_t)(row >> 1) * f->uv_stride;
        uint32_t *o = dst + (size_t)(row - y0) * dst_stride;
        int x;
        for (x = 0; x + 1 < w; x += 2) {
            int u0 = uu[x >> 1], v0 = vv[x >> 1];
            int rv = ((409 * v0) >> 8) - 223;
            int gv = 135 - ((100 * u0) >> 8) - ((208 * v0) >> 8);
            int bu = ((516 * u0) >> 8) - 277;
            int y_a = g_ky[yy[x]], y_b = g_ky[yy[x + 1]];
            o[x] = pack_rgb(y_a + rv, y_a + gv, y_a + bu);
            o[x + 1] = pack_rgb(y_b + rv, y_b + gv, y_b + bu);
        }
        if (x < w) {
            int u0 = uu[x >> 1], v0 = vv[x >> 1], y_a = g_ky[yy[x]];
            o[x] = pack_rgb(y_a + ((409 * v0) >> 8) - 223,
                            y_a + 135 - ((100 * u0) >> 8) - ((208 * v0) >> 8),
                            y_a + ((516 * u0) >> 8) - 277);
        }
    }
}
