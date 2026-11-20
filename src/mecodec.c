#include "mecodec.h"
#include "vp8fast.h"
#include "jpegfast.h"
#include "imgscale.h"
#include "mebump.h"
#include <string.h>

void mecodec_prepare(void) {
    vp8f_prepare();
    imgscale_prepare();
}

int mecodec_tables_ready(void) { return vp8f_tables_ready() && imgscale_lut_ready(); }

int mecodec_probe(const uint8_t *data, size_t len, MeProbe *p) {
    Vp8WebpInfo wi;
    JpegInfo ji;
    memset(p, 0, sizeof(*p));
    if (vp8f_webp_info(data, len, &wi)) {
        if (wi.has_alpha || wi.animated || wi.lossless || !wi.vp8 || wi.width <= 0 || wi.height <= 0) return 0;
        p->kind = MECODEC_WEBP; p->w = wi.width; p->h = wi.height;
        return 1;
    }
    if (jpegf_info(data, len, &ji)) {
        int i;
        p->kind = MECODEC_JPEG; p->w = ji.width; p->h = ji.height; p->ncomp = ji.ncomp;
        for (i = 0; i < 3; ++i) { p->hs[i] = ji.hs[i]; p->vs[i] = ji.vs[i]; }
        return 1;
    }
    return 0;
}

/* JPEG planes that need no resampling are read in place; the others get a tw x th plane. */
static int jpeg_planes_to_scale(const JpegInfo *ji, int denom, int tw, int th) {
    int i, n = 0;
    for (i = 0; i < ji->ncomp; ++i) {
        int cw, ch; float ex, ey;
        jpegf_plane_extent(ji, denom, i, &cw, &ch, &ex, &ey);
        if (!(cw == tw && ch == th && ex == (float)cw && ey == (float)ch)) ++n;
    }
    return n;
}

/* ---- Fast chroma upsampling for JPEG ------------------------------------------------------------
 * A 4:2:0 / 4:2:2 JPEG decoded at 1:1 (luma needs no resize) has chroma planes of half width and/or
 * height. Sending them through the general Lanczos scaler costs more than the whole decode (about
 * 5 s for a 1138x1700 page on the ME). libjpeg's own default, the 3:1 "triangle" 2x upsample, is
 * visually the same at 2x and costs a few operations per sample. It runs row by row straight into the
 * RGB conversion, so no full-size chroma planes are needed either: 8 * tw bytes of row buffers.
 * Anything else (other ratios, downscaled output) keeps the general scaler. */
static int chroma_fast_factors(int lcw, int lch, float lex, float ley, int tw, int th,
                               int cw, int ch, int *fx, int *fy) {
    if (!(lcw == tw && lch == th && lex == (float)lcw && ley == (float)lch)) return 0;
    if (cw == tw) *fx = 1;
    else if (2 * cw >= tw && 2 * cw - tw <= 1) *fx = 2;
    else return 0;
    if (ch == th) *fy = 1;
    else if (2 * ch >= th && 2 * ch - th <= 1) *fy = 2;
    else return 0;
    return 1;
}

typedef struct {
    uint8_t *hbuf[3];      /* horizontally upsampled source rows r, indexed by r % 3 */
    int hid[3];
    uint8_t *out;          /* vertically blended row */
    const uint8_t *src;
    int stride, cw, ch, tw, fx, fy;
} ChromaRows;

static void chroma_hrow(uint8_t *dst, const uint8_t *src, int cw, int tw, int fx) {
    int i;
    if (fx == 1) { memcpy(dst, src, (size_t)tw); return; }
    dst[0] = src[0];
    for (i = 0; i < cw; ++i) {
        int c = src[i];
        if (i > 0 && 2 * i < tw) dst[2 * i] = (uint8_t)((3 * c + src[i - 1] + 1) >> 2);
        if (2 * i + 1 < tw) dst[2 * i + 1] = (i + 1 < cw) ? (uint8_t)((3 * c + src[i + 1] + 2) >> 2) : (uint8_t)c;
    }
}

static const uint8_t *chroma_h(ChromaRows *c, int r) {
    int s = r % 3;
    if (c->hid[s] != r) {
        chroma_hrow(c->hbuf[s], c->src + (size_t)r * (size_t)c->stride, c->cw, c->tw, c->fx);
        c->hid[s] = r;
    }
    return c->hbuf[s];
}

/* Output row y of the upsampled chroma plane. The result is valid until the next call. */
static const uint8_t *chroma_row(ChromaRows *c, int y) {
    int r = c->fy == 2 ? (y >> 1) : y, nb, i;
    const uint8_t *a = chroma_h(c, r), *b;
    if (c->fy == 1) return a;
    nb = (y & 1) ? (r + 1 < c->ch ? r + 1 : r) : (r > 0 ? r - 1 : r);
    if (nb == r) return a;
    b = chroma_h(c, nb);
    {
        int bias = (y & 1) ? 2 : 1;
        for (i = 0; i < c->tw; ++i) c->out[i] = (uint8_t)((3 * a[i] + b[i] + bias) >> 2);
    }
    return c->out;
}

static void chroma_init(ChromaRows *c, uint8_t *mem, const JpegPlanes *jp, int i, int tw, int fx, int fy) {
    int k;
    for (k = 0; k < 3; ++k) { c->hbuf[k] = mem + (size_t)k * (size_t)tw; c->hid[k] = -1; }
    c->out = mem + (size_t)3 * (size_t)tw;
    c->src = jp->plane[i]; c->stride = jp->stride[i];
    c->cw = jp->cw[i]; c->ch = jp->ch[i]; c->tw = tw; c->fx = fx; c->fy = fy;
}

size_t mecodec_arena_bytes(const MeProbe *p, int tw, int th, int opt) {
    size_t base;
    int sw, sh, n;
    if (p->kind == MECODEC_WEBP) {
        base = vp8f_arena_bytes(p->w, p->h);
        if (tw == p->w && th == p->h) return base + 4096U;   /* native: no resize planes */
        sw = p->w; sh = p->h; n = 3;
    } else {
        JpegInfo ji; int i;
        ji.width = p->w; ji.height = p->h; ji.ncomp = p->ncomp;
        for (i = 0; i < 3; ++i) { ji.hs[i] = p->hs[i]; ji.vs[i] = p->vs[i]; }
        base = jpegf_arena_bytes(&ji, opt);
        if (ji.ncomp == 3) {
            int lcw, lch, ccw[2], cch[2], fx[2], fy[2]; float lex, ley, ex, ey;
            jpegf_plane_extent(&ji, opt, 0, &lcw, &lch, &lex, &ley);
            jpegf_plane_extent(&ji, opt, 1, &ccw[0], &cch[0], &ex, &ey);
            jpegf_plane_extent(&ji, opt, 2, &ccw[1], &cch[1], &ex, &ey);
            if (chroma_fast_factors(lcw, lch, lex, ley, tw, th, ccw[0], cch[0], &fx[0], &fy[0]) &&
                chroma_fast_factors(lcw, lch, lex, ley, tw, th, ccw[1], cch[1], &fx[1], &fy[1]) &&
                (fx[0] == 2 || fy[0] == 2 || fx[1] == 2 || fy[1] == 2))
                return base + (size_t)8 * (size_t)tw + 4096U;   /* row buffers only, see run_jpeg */
        }
        sw = (p->w + opt - 1) / opt; sh = (p->h + opt - 1) / opt;
        n = jpeg_planes_to_scale(&ji, opt, tw, th);
        if (n == 0) return base + 4096U;
    }
    return base + (size_t)n * (size_t)tw * (size_t)th + (size_t)n * imgscale_arena_bytes(sw, sh, tw, th) + 4096U;
}

#define SET_ERR(d, msg) do { (d)->err = (uintptr_t)(msg); (d)->ok = 0; } while (0)

static void run_webp(MeJobDesc *d) {
    Vp8Frame f;
    Vp8WebpInfo wi;
    const char *err = NULL;
    Bump bump;
    int tw = (int)d->tw, th = (int)d->th;
    uint32_t *out = (uint32_t *)d->out;
    bump_init(&bump, (void *)d->arena, d->arena_size);
    if (!vp8f_webp_info((const uint8_t *)d->in, d->in_len, &wi) || !wi.vp8) {
        SET_ERR(d, "mecodec: not a lossy WebP");
        return;
    }
    d->stage = 1;
    if (!vp8f_decode_arena(wi.vp8, wi.vp8_size, (int)d->opt, &f,
                           bump.p, bump.left, &err)) {
        SET_ERR(d, err ? err : "VP8 decode failed");
        return;
    }
    /* The decoder consumed its share from the front of the arena; take the rest. vp8f_arena_bytes()
     * is not a multiple of 16 (it depends on the width in macroblocks), so the remainder has to be
     * re-aligned: the scalers below keep int / int32 / size_t arrays in it, and the ME raises an
     * address error on a misaligned word access instead of tolerating it like the host does. */
    {
        size_t used = vp8f_arena_bytes((int)d->w, (int)d->h);
        if (used + 16U > bump.left) { SET_ERR(d, "mecodec: arena too small"); return; }
        bump_init(&bump, bump.p + used, bump.left - used);
    }
    if (tw == f.width && th == f.height) {
        d->stage = 5;
        vp8f_to_native(&f, 0, f.height, out, tw);
    } else {
        int cw = (f.width + 1) / 2, ch = (f.height + 1) / 2, y;
        size_t plane = (size_t)tw * (size_t)th;
        uint8_t *planes = (uint8_t *)bump_alloc(&bump, plane * 3U);
        if (!planes ||
            (d->stage = 2, !imgscale_plane_b(f.y, f.y_stride, f.width, f.height, planes, tw, tw, th, IMGSCALE_AUTO, &bump)) ||
            (d->stage = 3, !imgscale_plane_e(f.u, f.uv_stride, cw, ch, planes + plane, tw, tw, th, IMGSCALE_AUTO,
                              (float)f.width * 0.5f, (float)f.height * 0.5f, &bump)) ||
            (d->stage = 4, !imgscale_plane_e(f.v, f.uv_stride, cw, ch, planes + 2 * plane, tw, tw, th, IMGSCALE_AUTO,
                              (float)f.width * 0.5f, (float)f.height * 0.5f, &bump))) {
            SET_ERR(d, "mecodec: scale failed (workspace too small, or the Lanczos table is not visible to the ME)");
            return;
        }
        d->stage = 5;
        for (y = 0; y < th; ++y)
            vp8f_yuv444_row_to_native(planes + (size_t)y * tw, planes + plane + (size_t)y * tw,
                                      planes + 2 * plane + (size_t)y * tw, out + (size_t)y * tw, tw);
    }
    d->stage = 6;
    d->ok = 1;
}

static void run_jpeg(MeJobDesc *d) {
    JpegPlanes jp;
    const char *err = NULL;
    Bump bump;
    int tw = (int)d->tw, th = (int)d->th, i, y;
    uint32_t *out = (uint32_t *)d->out;
    JpegInfo ji;
    size_t used;
    const uint8_t *pp[3] = {NULL, NULL, NULL};   /* final plane data: decoded in place, or scaled */
    int ps[3] = {0, 0, 0};
    if (!jpegf_info((const uint8_t *)d->in, d->in_len, &ji)) { SET_ERR(d, "mecodec: not a supported JPEG"); return; }
    used = jpegf_arena_bytes(&ji, (int)d->opt);
    if (used + 16U > d->arena_size) { SET_ERR(d, "mecodec: arena too small"); return; }
    d->stage = 1;
    if (!jpegf_decode((const uint8_t *)d->in, d->in_len, (int)d->opt, &jp,
                      (void *)d->arena, used, &err)) {
        SET_ERR(d, err ? err : "JPEG decode failed");
        return;
    }
    bump_init(&bump, (void *)(d->arena + used), d->arena_size - used);
    if (jp.ncomp == 3) {
        int fx[3] = {1, 1, 1}, fy[3] = {1, 1, 1};
        if (chroma_fast_factors(jp.cw[0], jp.ch[0], jp.ex[0], jp.ey[0], tw, th, jp.cw[1], jp.ch[1], &fx[1], &fy[1]) &&
            chroma_fast_factors(jp.cw[0], jp.ch[0], jp.ex[0], jp.ey[0], tw, th, jp.cw[2], jp.ch[2], &fx[2], &fy[2]) &&
            (fx[1] == 2 || fy[1] == 2 || fx[2] == 2 || fy[2] == 2)) {
            ChromaRows cu, cv;
            uint8_t *mem = (uint8_t *)bump_alloc(&bump, (size_t)8 * (size_t)tw);
            if (!mem) { SET_ERR(d, "mecodec: chroma row workspace too small"); return; }
            chroma_init(&cu, mem, &jp, 1, tw, fx[1], fy[1]);
            chroma_init(&cv, mem + (size_t)4 * (size_t)tw, &jp, 2, tw, fx[2], fy[2]);
            d->stage = 5;
            for (y = 0; y < th; ++y) {
                const uint8_t *ur = chroma_row(&cu, y), *vr = chroma_row(&cv, y);
                jpegf_yuv444_row_to_native(jp.plane[0] + (size_t)y * (size_t)jp.stride[0], ur, vr,
                                           out + (size_t)y * (size_t)tw, tw);
            }
            d->stage = 6;
            d->ok = 1;
            return;
        }
    }
    {
        size_t plane = (size_t)tw * (size_t)th;
        int nscale = 0, k = 0;
        uint8_t *planes;
        for (i = 0; i < jp.ncomp; ++i)
            if (!(jp.cw[i] == tw && jp.ch[i] == th && jp.ex[i] == (float)jp.cw[i] && jp.ey[i] == (float)jp.ch[i])) ++nscale;
        planes = nscale ? (uint8_t *)bump_alloc(&bump, plane * (size_t)nscale) : NULL;
        if (nscale && !planes) { SET_ERR(d, "mecodec: scale workspace too small"); return; }
        for (i = 0; i < jp.ncomp; ++i) {
            if (jp.cw[i] == tw && jp.ch[i] == th && jp.ex[i] == (float)jp.cw[i] && jp.ey[i] == (float)jp.ch[i]) {
                /* imgscale would only memcpy this plane: read the decoded one directly */
                pp[i] = jp.plane[i]; ps[i] = jp.stride[i];
                continue;
            }
            d->stage = 20u + (uint32_t)i;
            if (!imgscale_plane_e(jp.plane[i], jp.stride[i], jp.cw[i], jp.ch[i], planes + (size_t)k * plane,
                                  tw, tw, th, IMGSCALE_AUTO, jp.ex[i], jp.ey[i], &bump)) {
                SET_ERR(d, "mecodec: scale failed (workspace too small, or the Lanczos table is not visible to the ME)");
                return;
            }
            pp[i] = planes + (size_t)k * plane; ps[i] = tw;
            ++k;
        }
        d->stage = 5;
        for (y = 0; y < th; ++y)
            jpegf_yuv444_row_to_native(pp[0] + (size_t)y * (size_t)ps[0],
                                       jp.ncomp == 3 ? pp[1] + (size_t)y * (size_t)ps[1] : NULL,
                                       jp.ncomp == 3 ? pp[2] + (size_t)y * (size_t)ps[2] : NULL,
                                       out + (size_t)y * tw, tw);
    }
    d->stage = 6;
    d->ok = 1;
}

void mecodec_run(MeJobDesc *d) {
    d->ok = 0;
    d->err = 0;
    d->stage = 0;
    if (!mecodec_tables_ready()) {
        /* mecodec_prepare() ran on the main CPU but its result is not visible here (D-cache not
         * written back). Never rebuild the tables on the ME: report it. */
        SET_ERR(d, "mecodec: VP8/Lanczos tables not visible to the ME (main-CPU cache not written back)");
        return;
    }
    if (d->kind == MECODEC_WEBP) run_webp(d);
    else if (d->kind == MECODEC_JPEG) run_jpeg(d);
    else SET_ERR(d, "mecodec: unknown kind");
}
