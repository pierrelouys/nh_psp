/* imgscale: integer 8-bit plane resampling (no PSP headers, host-testable).
 *
 *   box     - area average with integer bounds; ~2 adds per source pixel.
 *             Right for large reductions (thumbnails).
 *   lanczos - separable Lanczos-3 (Q14 weights), vertical pass first with
 *             sequential row access, no divisions, int32 only. Supports
 *             enlarging too (needed for 4:2:0 chroma -> output resolution).
 *
 * imgscale_plane() picks box when both axes shrink by >= 3x, else Lanczos.
 */
#ifndef IMGSCALE_H
#define IMGSCALE_H
#include <stdint.h>

#define IMGSCALE_AUTO 0
#define IMGSCALE_BOX 1
#define IMGSCALE_LANCZOS 2

/* returns 1 on success, 0 on allocation failure */
int imgscale_plane(const uint8_t *src, int sstride, int sw, int sh,
                   uint8_t *dst, int dstride, int dw, int dh, int mode);
#include "mebump.h"
/* Allocation-free variant: workspace comes from `bp` (NULL = malloc). */
int imgscale_plane_b(const uint8_t *src, int sstride, int sw, int sh,
                     uint8_t *dst, int dstride, int dw, int dh, int mode, Bump *bp);
/* Like imgscale_plane_b, but the plane covers exactly ex x ey source pixels
 * (<= sw x sh): used for reduced-size JPEG planes and odd-sized 4:2:0 chroma,
 * where the stored plane is rounded up. */
int imgscale_plane_e(const uint8_t *src, int sstride, int sw, int sh,
                     uint8_t *dst, int dstride, int dw, int dh, int mode,
                     float ex, float ey, Bump *bp);
/* Build shared lookup data on the main CPU before any Media Engine job. */
void imgscale_prepare(void);
int imgscale_lut_ready(void);   /* 1 once imgscale_prepare() ran and is visible to the caller */
size_t imgscale_arena_bytes(int sw, int sh, int dw, int dh);
#endif
