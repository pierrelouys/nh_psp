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
#endif
