/* jpegfast: baseline/extended-sequential Huffman JPEG decoder, 8-bit, 1 or 3
 * components, any sampling factors <= 4, restart intervals supported.
 *
 * Built for the Media Engine job system: every allocation comes from a
 * caller-supplied arena, no global state is written, integer arithmetic only.
 * Progressive, arithmetic, 12-bit, CMYK and multi-scan files are reported as
 * unsupported (the caller then uses libjpeg on the main CPU).
 *
 * Decoding can happen at 1/1, 1/2, 1/4 or 1/8 size directly in the DCT domain
 * (reduced inverse transforms), which is what makes thumbnails cheap.
 * Output is raw component planes; imgscale.c resamples each plane to the final
 * size and jpegf_yuv444_row_to_native() produces the pixels.
 */
#ifndef JPEGFAST_H
#define JPEGFAST_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int width, height;     /* full-size image */
    int ncomp;             /* 1 or 3 */
    int hs[3], vs[3];      /* sampling factors per component (from the frame header) */
} JpegInfo;

typedef struct {
    int ncomp;
    int denom;                     /* 1,2,4,8 */
    int width, height;             /* luma size after reduction */
    uint8_t *plane[3];
    int stride[3];
    int cw[3], ch[3];              /* stored size of each plane */
    float ex[3], ey[3];            /* exact source extent covered (<= cw x ch) */
} JpegPlanes;

/* 1 if the file is a JPEG this decoder can handle (headers only parsed). */
int jpegf_info(const uint8_t *data, size_t len, JpegInfo *info);
/* Largest denom in {1,2,4,8} whose reduced size is still >= tw x th. */
int jpegf_pick_denom(int w, int h, int tw, int th);
/* Exact decoder arena need for this file (info must come from jpegf_info()). */
size_t jpegf_arena_bytes(const JpegInfo *info, int denom);
/* Stored size and exact source extent of component i's plane after decoding at 1/denom; identical to
 * what jpegf_decode() reports in JpegPlanes, so callers can size buffers before decoding. */
void jpegf_plane_extent(const JpegInfo *info, int denom, int i, int *cw, int *ch, float *ex, float *ey);
/* Returns 1 on success; err_out gets a string literal on failure. */
int jpegf_decode(const uint8_t *data, size_t len, int denom, JpegPlanes *out,
                 void *arena, size_t arena_size, const char **err_out);
/* JFIF YCbCr (or gray when u == NULL) -> 0xAABBGGRR, alpha 255. */
void jpegf_yuv444_row_to_native(const uint8_t *y, const uint8_t *u, const uint8_t *v,
                                uint32_t *dst, int w);
#endif
