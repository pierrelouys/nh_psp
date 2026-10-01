/* tiny-webp integration for PSP: VP8/lossy WebP only in practice.
 * SIMD is disabled because the PSP MIPS CPU has no SSE2.
 */
#define twp_NO_SIMD
#define twp_SIGNED_RIGHT_SHIFT_FIX
#define twp_IMPLEMENTATION
#include "../third_party/tiny_webp.h"
