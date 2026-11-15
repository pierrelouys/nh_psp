/* vp8fast: small, allocation-light VP8 key-frame decoder for lossy WebP.
 *
 * Written for the PSP's Allegrex core (in-order MIPS32, 16 KB data cache, no
 * unaligned loads, cheap clz, expensive divides/64-bit maths):
 *   - macroblocks are reconstructed in a ~1 KB work buffer that stays in the
 *     data cache, then copied into the frame planes;
 *   - one macroblock row is decoded, then loop-filtered while still hot;
 *   - DC-only / three-coefficient inverse transforms, no divisions anywhere,
 *     32-bit bit reader refilled three bytes at a time, table-free clamps;
 *   - the loop filter can be skipped entirely (thumbnails, heavy downscales);
 *   - no RGBA intermediate: callers scale / convert straight from Y/U/V.
 *
 * The output is bit-exact with libwebp's YUV output (tests/vp8_check.py).
 * Only the pieces WebP can contain are implemented (key frames, all intra
 * modes, segments, multiple token partitions, simple + normal loop filter).
 * Anything else (VP8X animation, ALPH alpha, VP8L lossless) is reported as
 * unsupported so the caller can use another decoder.
 */
#ifndef VP8FAST_H
#define VP8FAST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int width, height;          /* visible size                              */
    int mb_w, mb_h;             /* size in 16x16 macroblocks                 */
    uint8_t *y, *u, *v;         /* planes, macroblock aligned                */
    int y_stride, uv_stride;
    void *mem;                  /* owner of the planes                       */
} Vp8Frame;

typedef struct {
    int width, height;
    int has_alpha;              /* ALPH chunk present                        */
    int lossless;               /* VP8L                                      */
    int animated;
    const uint8_t *vp8;         /* start of the VP8 key-frame payload        */
    size_t vp8_size;
} Vp8WebpInfo;

/* Parses a RIFF/WEBP container. Returns 1 if a lossy bitstream was located
 * (fields filled), 0 otherwise. */
int vp8f_webp_info(const uint8_t *data, size_t size, Vp8WebpInfo *info);

/* Decodes the key frame. skip_loop_filter != 0 omits the deblocking pass
 * (the output then differs slightly from the reference, intentionally).
 * Returns 1 on success. On failure vp8f_error() describes the problem. */
int vp8f_decode(const uint8_t *vp8, size_t size, int skip_loop_filter,
                Vp8Frame *out);

/* Same decoder with every allocation taken from `arena` (no malloc, no writes
 * to global state): safe to run on the Media Engine. Needs
 * vp8f_arena_bytes(w, h) bytes; the frame planes live inside the arena and
 * must not be freed. On failure *err_out points at a string literal. */
int vp8f_decode_arena(const uint8_t *vp8, size_t size, int skip_loop_filter, Vp8Frame *out,
                      void *arena, size_t arena_size, const char **err_out);
size_t vp8f_arena_bytes(int w, int h);
/* Initialise the shared lookup tables (main CPU, before any ME job). */
int vp8f_tables_ready(void);   /* 1 once vp8f_prepare() ran and is visible to the caller */
void vp8f_prepare(void);

void vp8f_free(Vp8Frame *frame);
const char *vp8f_error(void);

/* YUV 4:2:0 -> packed 0xAABBGGRR (little-endian R,G,B,A bytes), alpha = 255.
 * Same BT.601 integer transform the previous tiny-webp path used. Chroma is
 * replicated (nearest). Converts rows [y0, y1) of the visible area into dst,
 * which holds frame->width pixels per row at dst_stride (in pixels). */
void vp8f_to_native(const Vp8Frame *frame, int y0, int y1,
                    uint32_t *dst, int dst_stride);

/* Converts one already-resampled row of Y/U/V (all full width, 8 bit) to
 * packed pixels. Used after the scalers in imgscale.c. */
void vp8f_yuv444_row_to_native(const uint8_t *y, const uint8_t *u,
                               const uint8_t *v, uint32_t *dst, int w);

#ifdef __cplusplus
}
#endif

#endif
