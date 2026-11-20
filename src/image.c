#include "app.h"
#include "memprof.h"
#include <stdarg.h>
#include <jpeglib.h>
#include <png.h>
#include <gif_lib.h>
#include <setjmp.h>
#include <math.h>
#include <psppower.h>
#include <pspjpeg.h>
#include <psputility_avmodules.h>
#include "../third_party/tiny_webp.h"
#include "vp8fast.h"
#include "imgscale.h"
#include "jpegfast.h"
#include "mecodec.h"
#include "me_host.h"

typedef struct { const unsigned char *p; size_t len, pos; } PngMem;

typedef struct {
    int source_size, dest_size;
    int *start;
    int *count;
    int16_t *weights; /* signed Q14 Lanczos-3 coefficients */
    size_t *off;      /* start of each output sample's weights */
    size_t total;
} ImageAxis;

typedef struct {
    int source_w, source_h;
    int output_w, output_h;
    uint32_t *pixels;
    uint32_t *source_row;     /* one RGBA source row, packed R in low byte */
    uint16_t *horizontal;     /* one horizontally-filtered RGBA row, Q8 */
    int32_t *vertical;        /* eight in-flight output rows, Q8 * Q14 */
    int row_id[8];
    int slot_opaque[8];
    int y_cursor;
    ImageAxis x_axis, y_axis;
} ImageSink;

/* There is no pixel-count limit: a page of any size is attempted, and running out of memory is a
 * recoverable error (see reader.c: evict cache, then retry with a smaller output). These are format
 * sanity bounds only: JPEG stores 16-bit dimensions, the WebP bitstream 14-bit ones. */
#define IMAGE_MAX_DIMENSION 65535
#define IMAGE_MAX_WEBP_DIMENSION 16383
#define IMAGE_FILTER_ONE 16384
#define IMAGE_FILTER_RING 8

static char g_image_error[256];
static void image_set_error(const char *fmt, ...);

static void image_report_activity(const char *text) {
    ui_loading_note(text);
    http_set_activity(text);
}

static int g_psp_jpeg_module_loaded;
static int g_psp_jpeg_initialized;

/* sceJpeg is the firmware JPEG decoder backed by the PSP Media Engine. It
 * accepts 4:2:0 baseline JPEG. The application selects this route explicitly
 * from the JPEG SOF sampling factors; a failure after selection is reported
 * as a decode error, never hidden by retrying a different decoder. */
static int image_psp_jpeg_init(void) {
    int rc;
    if (g_psp_jpeg_initialized) return 1;
    if (!g_psp_jpeg_module_loaded) {
        rc = sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
        if (rc < 0) {
            image_set_error("Media Engine AVCODEC module load failed: 0x%08X", (unsigned int)rc);
            return 0;
        }
        g_psp_jpeg_module_loaded = 1;
    }
    rc = sceJpegInitMJpeg();
    if (rc < 0) {
        image_set_error("Media Engine JPEG init failed: 0x%08X", (unsigned int)rc);
        return 0;
    }
    g_psp_jpeg_initialized = 1;
    return 1;
}

/* Return 1 only for baseline, three-component YCbCr 4:2:0 JPEGs supported by
 * sceJpegDecodeMJpeg. Unsupported sampling/progressive JPEGs remain on the
 * regular libjpeg path; supported files never silently drop back on errors. */
static int image_jpeg_420_info(const unsigned char *data, size_t len,
                               int *width, int *height) {
    size_t pos = 2;
    if (!data || len < 4 || data[0] != 0xFF || data[1] != 0xD8) return 0;
    while (pos + 4 <= len) {
        unsigned int marker;
        size_t seglen;
        while (pos < len && data[pos] != 0xFF) ++pos;
        while (pos < len && data[pos] == 0xFF) ++pos;
        if (pos >= len) break;
        marker = data[pos++];
        if (marker == 0xD9 || marker == 0xDA) break;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (pos + 2 > len) break;
        seglen = ((size_t)data[pos] << 8) | data[pos + 1];
        if (seglen < 2 || seglen > len - pos) break;
        if (marker == 0xC0) {
            const unsigned char *sof = data + pos + 2;
            unsigned int components;
            int h, w;
            if (seglen < 8) return 0;
            h = ((int)sof[1] << 8) | sof[2];
            w = ((int)sof[3] << 8) | sof[4];
            components = sof[5];
            if (components != 3 || seglen < (size_t)(8 + 3 * components)) return 0;
            /* Sampling factors, not component labels, identify the 4:2:0
             * Y/Cb/Cr layout; JPEG component IDs are not fixed by the format. */
            if (sof[7] != 0x22 || sof[10] != 0x11 || sof[13] != 0x11) return 0;
            if (w <= 0 || h <= 0) return 0;
            if (width) *width = w;
            if (height) *height = h;
            return 1;
        }
        /* Other SOF markers include progressive/non-baseline variants. */
        if (marker >= 0xC1 && marker <= 0xCF &&
            marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
            return 0;
        pos += seglen;
    }
    return 0;
}

/* The PSP framebuffer's packed image convention used by this app is
 * AABBGGRR (little-endian bytes R,G,B,A). */
static uint32_t image_pack_pixel(unsigned int r, unsigned int g,
                                 unsigned int b, unsigned int a) {
    return ((uint32_t)a << 24) | ((uint32_t)b << 16) |
           ((uint32_t)g << 8) | (uint32_t)r;
}

static void image_set_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_image_error, sizeof(g_image_error), fmt, ap);
    va_end(ap);
}

const char *image_last_error(void) {
    return g_image_error[0] ? g_image_error : "none";
}

void image_shutdown(void) {
    if (g_psp_jpeg_initialized) {
        int rc = sceJpegFinishMJpeg();
        if (rc < 0) nh_diag("JPEG Media Engine finish failed: 0x%08X", (unsigned int)rc);
        g_psp_jpeg_initialized = 0;
    }
    if (g_psp_jpeg_module_loaded) {
        int rc = sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
        if (rc < 0) nh_diag("AVCODEC module unload failed: 0x%08X", (unsigned int)rc);
        g_psp_jpeg_module_loaded = 0;
    }
}

const char *image_detect_type(const unsigned char *data, size_t len) {
    if (!data || !len) return "empty";
    if (len >= 2 && data[0] == 0xFF && data[1] == 0xD8) return "jpeg";
    if (len >= 8 && !png_sig_cmp(data, 0, 8)) return "png";
    if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) return "webp";
    if (len >= 6 && (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0)) return "gif";
    return "unknown";
}

static void image_target_size(int source_w, int source_h, int max_w, int max_h,
                              int *output_w, int *output_h) {
    int w = source_w, h = source_h;
    if (max_w > 0 && max_h > 0 && (w > max_w || h > max_h)) {
        if ((long long)w * max_h >= (long long)h * max_w) {
            w = max_w;
            h = (int)(((long long)source_h * w + source_w / 2) / source_w);
        } else {
            h = max_h;
            w = (int)(((long long)source_w * h + source_h / 2) / source_h);
        }
        if (w < 1) w = 1;
        if (h < 1) h = 1;
    }
    if (w > IMAGE_MAX_DIMENSION) {
        h = (int)(((long long)h * IMAGE_MAX_DIMENSION + w / 2) / w);
        w = IMAGE_MAX_DIMENSION;
        if (h < 1) h = 1;
    }
    if (h > IMAGE_MAX_DIMENSION) {
        w = (int)(((long long)w * IMAGE_MAX_DIMENSION + h / 2) / h);
        h = IMAGE_MAX_DIMENSION;
        if (w < 1) w = 1;
    }
    *output_w = w;
    *output_h = h;
}

/* Lanczos-3 kernel in single precision. The PSP FPU is single-precision only, so double sin() is a
 * software routine costing ~100 us per call (a 400x565 -> 193x272 resize spent 1.3 s building weights).
 * sinc(x) * sinc(x/3) = 3 * sin(t/3) * sin(t) / t^2 with t = pi*x, and sin(t) = s * (3 - 4 s^2) for
 * s = sin(t/3), so one sinf() per tap is enough. */
static float image_lanczos3f(float x) {
    const float pi = 3.14159265358979f;
    float t, s, s3;
    x = fabsf(x);
    if (x >= 3.0f) return 0.0f;
    if (x < 1.0e-6f) return 1.0f;
    t = pi * x;
    s = sinf(t * (1.0f / 3.0f));
    s3 = s * (3.0f - 4.0f * s * s);
    return 3.0f * s * s3 / (t * t);
}

static void image_axis_dispose(ImageAxis *axis) {
    if (!axis) return;
    free(axis->start);
    free(axis->count);
    free(axis->weights);
    free(axis->off);
    memset(axis, 0, sizeof(*axis));
}

/* Build a normalized, edge-aware Lanczos-3 low-pass filter for each output
 * sample. The kernel widens with the reduction ratio, suppressing aliasing
 * while retaining substantially more detail than a box/area average. */
static int image_axis_init(ImageAxis *axis, int source_size, int dest_size) {
    double scale;
    size_t total = 0;
    int max_count = 1;
    float *tap = NULL;
    if (!axis || source_size <= 0 || dest_size <= 0 || dest_size > source_size) return 0;
    memset(axis, 0, sizeof(*axis));
    axis->source_size = source_size;
    axis->dest_size = dest_size;
    axis->start = (int *)malloc((size_t)dest_size * sizeof(int));
    axis->count = (int *)malloc((size_t)dest_size * sizeof(int));
    axis->off = (size_t *)malloc((size_t)dest_size * sizeof(size_t));
    if (!axis->start || !axis->count || !axis->off) goto fail;
    if (source_size == dest_size) {
        axis->weights = (int16_t *)malloc((size_t)dest_size * sizeof(int16_t));
        if (!axis->weights) goto fail;
        for (int d = 0; d < dest_size; ++d) {
            axis->start[d] = d;
            axis->count[d] = 1;
            axis->off[d] = (size_t)d;
            axis->weights[d] = IMAGE_FILTER_ONE;
        }
        axis->total = (size_t)dest_size;
        return 1;
    }
    scale = (double)source_size / (double)dest_size;
    for (int d = 0; d < dest_size; ++d) {
        double center = ((double)d + 0.5) * scale - 0.5;
        double radius = 3.0 * scale;
        int first = (int)ceil(center - radius);
        int last = (int)floor(center + radius);
        if (first < 0) first = 0;
        if (last >= source_size) last = source_size - 1;
        if (last < first) {
            int nearest = (int)floor(center + 0.5);
            if (nearest < 0) nearest = 0;
            if (nearest >= source_size) nearest = source_size - 1;
            first = last = nearest;
        }
        axis->start[d] = first;
        axis->count[d] = last - first + 1;
        if (axis->count[d] > max_count) max_count = axis->count[d];
        axis->off[d] = total;
        if (total > (size_t)-1 - (size_t)axis->count[d]) goto fail;
        total += (size_t)axis->count[d];
    }
    if (!total || total > (size_t)-1 / sizeof(int16_t)) goto fail;
    axis->weights = (int16_t *)malloc(total * sizeof(int16_t));
    if (!axis->weights) goto fail;
    axis->total = total;

    tap = (float *)malloc((size_t)max_count * sizeof(float));
    if (!tap) goto fail;
    {
        const float inv_scale = (float)(1.0 / scale);
        size_t offset = 0;
        for (int d = 0; d < dest_size; ++d) {
            const float center = (float)(((double)d + 0.5) * scale - 0.5);
            float sum = 0.0f;
            int isum = 0;
            int nearest_tap = 0;
            float nearest_dist = 1.0e30f;
            for (int j = 0; j < axis->count[d]; ++j) {
                float dx = (float)(axis->start[d] + j) - center;
                float adx = fabsf(dx);
                tap[j] = image_lanczos3f(dx * inv_scale);
                axis->weights[offset + (size_t)j] = 0;
                sum += tap[j];
                if (adx < nearest_dist) {
                    nearest_dist = adx;
                    nearest_tap = j;
                }
            }
            if (fabsf(sum) < 1.0e-9f) {
                axis->weights[offset + (size_t)nearest_tap] = IMAGE_FILTER_ONE;
                isum = IMAGE_FILTER_ONE;
            } else {
                const float norm = (float)IMAGE_FILTER_ONE / sum;
                for (int j = 0; j < axis->count[d]; ++j) {
                    long q = lroundf(tap[j] * norm);
                    if (q < -32768L) q = -32768L;
                    if (q > 32767L) q = 32767L;
                    axis->weights[offset + (size_t)j] = (int16_t)q;
                    isum += (int)q;
                }
                {
                    int adjusted = (int)axis->weights[offset + (size_t)nearest_tap] +
                                   (IMAGE_FILTER_ONE - isum);
                    if (adjusted < -32768) adjusted = -32768;
                    if (adjusted > 32767) adjusted = 32767;
                    axis->weights[offset + (size_t)nearest_tap] = (int16_t)adjusted;
                }
            }
            offset += (size_t)axis->count[d];
        }
    }
    free(tap);
    return 1;
fail:
    free(tap);
    image_axis_dispose(axis);
    return 0;
}

static void image_sink_dispose(ImageSink *sink);

static void image_sink_flush_row(ImageSink *sink, int slot) {
    int row = sink->row_id[slot];
    if (row < 0) return;
    int32_t *accum = sink->vertical + (size_t)slot * (size_t)sink->output_w * 4U;
    uint32_t *out = sink->pixels + (size_t)row * (size_t)sink->output_w;
    if (sink->slot_opaque[slot]) {
        /* Every contributing row was fully opaque: no un-premultiply and no
         * division (alpha is exactly 255 after the weights are normalised). */
        for (int x = 0; x < sink->output_w; ++x) {
            unsigned int c[3];
            for (int k = 0; k < 3; ++k) {
                int32_t v = (accum[(size_t)x * 4U + (size_t)k] + IMAGE_FILTER_ONE / 2) >> 14;
                if (v < 0) v = 0;
                if (v > 65280) v = 65280;
                c[k] = (unsigned int)(v + 128) >> 8;
                if (c[k] > 255U) c[k] = 255U;
            }
            out[x] = image_pack_pixel(c[0], c[1], c[2], 255U);
        }
    } else {
        for (int x = 0; x < sink->output_w; ++x) {
            int32_t q[4];
            unsigned int a, r, g, b;
            for (int c = 0; c < 4; ++c) {
                int32_t v = (accum[(size_t)x * 4U + (size_t)c] + IMAGE_FILTER_ONE / 2) >> 14;
                if (v < 0) v = 0;
                if (v > 65280) v = 65280;
                q[c] = v;
            }
            a = (unsigned int)((q[3] + 128) / 256);
            if (q[3] > 0) {
                r = (unsigned int)((q[0] * 255 + q[3] / 2) / q[3]);
                g = (unsigned int)((q[1] * 255 + q[3] / 2) / q[3]);
                b = (unsigned int)((q[2] * 255 + q[3] / 2) / q[3]);
            } else {
                r = g = b = 0;
            }
            if (r > 255U) r = 255U;
            if (g > 255U) g = 255U;
            if (b > 255U) b = 255U;
            if (a > 255U) a = 255U;
            out[x] = image_pack_pixel(r, g, b, a);
        }
    }
    memset(accum, 0, (size_t)sink->output_w * 4U * sizeof(int32_t));
    sink->row_id[slot] = -1;
}

static void image_sink_process_row(ImageSink *sink, int sy) {
    size_t base = 0;
    int opaque = 1;
    for (int i = 0; i < sink->source_w; ++i)
        if ((sink->source_row[i] >> 24) != 255U) { opaque = 0; break; }

    /* Horizontal pass in plain int32 (8-bit * Q14 weights fit comfortably).
     * Opaque rows skip the premultiply and its per-tap divisions entirely. */
    if (opaque) {
        for (int dx = 0; dx < sink->output_w; ++dx) {
            const uint32_t *px = sink->source_row + sink->x_axis.start[dx];
            const int16_t *wt = sink->x_axis.weights + base;
            int count = sink->x_axis.count[dx];
            int32_t sr = 0, sg = 0, sb = 0;
            for (int j = 0; j < count; ++j) {
                uint32_t p = px[j];
                int w = wt[j];
                sr += (int32_t)(p & 255U) * w;
                sg += (int32_t)((p >> 8) & 255U) * w;
                sb += (int32_t)((p >> 16) & 255U) * w;
            }
            {
                int32_t v[3] = {sr, sg, sb};
                for (int c = 0; c < 3; ++c) {
                    int32_t q = (v[c] + 32) >> 6;
                    if (q < 0) q = 0;
                    if (q > 65280) q = 65280;
                    sink->horizontal[(size_t)dx * 4U + (size_t)c] = (uint16_t)q;
                }
                sink->horizontal[(size_t)dx * 4U + 3U] = 65280U;
            }
            base += (size_t)count;
        }
    } else {
        for (int dx = 0; dx < sink->output_w; ++dx) {
            int start = sink->x_axis.start[dx];
            int count = sink->x_axis.count[dx];
            int32_t sums[4] = {0, 0, 0, 0};
            for (int j = 0; j < count; ++j) {
                uint32_t p = sink->source_row[start + j];
                unsigned int r = p & 255U;
                unsigned int g = (p >> 8) & 255U;
                unsigned int b = (p >> 16) & 255U;
                unsigned int a = (p >> 24) & 255U;
                int weight = sink->x_axis.weights[base + (size_t)j];
                sums[0] += (int32_t)((r * a + 127U) / 255U) * weight;
                sums[1] += (int32_t)((g * a + 127U) / 255U) * weight;
                sums[2] += (int32_t)((b * a + 127U) / 255U) * weight;
                sums[3] += (int32_t)a * weight;
            }
            for (int c = 0; c < 4; ++c) {
                int32_t q = (sums[c] + 32) >> 6;
                if (q < 0) q = 0;
                if (q > 65280) q = 65280;
                sink->horizontal[(size_t)dx * 4U + (size_t)c] = (uint16_t)q;
            }
            base += (size_t)count;
        }
    }

    /* Vertical pass streams source rows into an eight-row ring; only the
     * output rows this source row touches are visited. */
    base = 0;
    {
        int dy = sink->y_cursor;
        /* y_cursor trails the first output row whose support has not ended */
        while (dy < sink->output_h &&
               sink->y_axis.start[dy] + sink->y_axis.count[dy] - 1 < sy) ++dy;
        sink->y_cursor = dy;
        base = sink->y_axis.off ? sink->y_axis.off[dy < sink->output_h ? dy : 0] : 0;
        for (; dy < sink->output_h; ++dy) {
            int first = sink->y_axis.start[dy];
            int count = sink->y_axis.count[dy];
            if (first > sy) break;
            if (sy < first + count) {
                int slot = dy % IMAGE_FILTER_RING;
                if (sink->row_id[slot] != dy) {
                    if (sink->row_id[slot] >= 0) image_sink_flush_row(sink, slot);
                    memset(sink->vertical + (size_t)slot * (size_t)sink->output_w * 4U,
                           0, (size_t)sink->output_w * 4U * sizeof(int32_t));
                    sink->row_id[slot] = dy;
                    sink->slot_opaque[slot] = 1;
                }
                if (!opaque) sink->slot_opaque[slot] = 0;
                {
                    int weight = sink->y_axis.weights[sink->y_axis.off[dy] + (size_t)(sy - first)];
                    int32_t *accum = sink->vertical + (size_t)slot * (size_t)sink->output_w * 4U;
                    const uint16_t *hz = sink->horizontal;
                    int n = sink->output_w * 4;
                    for (int x = 0; x < n; ++x) accum[x] += (int32_t)hz[x] * weight;
                }
                if (sy == first + count - 1) image_sink_flush_row(sink, slot);
            }
        }
    }
    (void)base;
}

static int image_sink_init(ImageSink *sink, int source_w, int source_h,
                           int max_w, int max_h) {
    size_t pixels;
    if (!sink || source_w <= 0 || source_h <= 0) return 0;
    memset(sink, 0, sizeof(*sink));
    sink->source_w = source_w;
    sink->source_h = source_h;
    for (int i = 0; i < IMAGE_FILTER_RING; ++i) sink->row_id[i] = -1;
    image_target_size(source_w, source_h, max_w, max_h,
                      &sink->output_w, &sink->output_h);
    pixels = (size_t)sink->output_w * (size_t)sink->output_h;
    sink->pixels = (uint32_t *)malloc(pixels * sizeof(uint32_t));
    if (!sink->pixels) {
        image_set_error("image output allocation failed: %dx%d", sink->output_w, sink->output_h);
        return 0;
    }
    if (sink->output_w != source_w || sink->output_h != source_h) {
        if (!image_axis_init(&sink->x_axis, source_w, sink->output_w) ||
            !image_axis_init(&sink->y_axis, source_h, sink->output_h)) {
            image_set_error("image Lanczos filter table allocation failed");
            image_sink_dispose(sink);
            return 0;
        }
        sink->source_row = (uint32_t *)malloc((size_t)source_w * sizeof(uint32_t));
        sink->horizontal = (uint16_t *)malloc((size_t)sink->output_w * 4U * sizeof(uint16_t));
        sink->vertical = (int32_t *)calloc((size_t)IMAGE_FILTER_RING *
                                           (size_t)sink->output_w * 4U, sizeof(int32_t));
        if (!sink->source_row || !sink->horizontal || !sink->vertical) {
            image_set_error("image Lanczos row workspace allocation failed");
            image_sink_dispose(sink);
            return 0;
        }
    }
    return 1;
}

static void image_sink_put(ImageSink *sink, int sx, int sy,
                           unsigned int r, unsigned int g,
                           unsigned int b, unsigned int a) {
    if (!sink || sx < 0 || sy < 0 || sx >= sink->source_w || sy >= sink->source_h) return;
    if (!sink->source_row) {
        sink->pixels[(size_t)sy * (size_t)sink->output_w + (size_t)sx] =
            image_pack_pixel(r, g, b, a);
    } else {
        sink->source_row[sx] = (uint32_t)(r & 255U) |
                               ((uint32_t)(g & 255U) << 8) |
                               ((uint32_t)(b & 255U) << 16) |
                               ((uint32_t)(a & 255U) << 24);
        if (sx == sink->source_w - 1) image_sink_process_row(sink, sy);
    }
}

static int image_sink_finish(ImageSink *sink, uint32_t **pixels, int *w, int *h) {
    if (!sink || !sink->pixels) return 0;
    if (sink->source_row) {
        for (int i = 0; i < IMAGE_FILTER_RING; ++i)
            if (sink->row_id[i] >= 0) image_sink_flush_row(sink, i);
        free(sink->source_row); sink->source_row = NULL;
        free(sink->horizontal); sink->horizontal = NULL;
        free(sink->vertical); sink->vertical = NULL;
        image_axis_dispose(&sink->x_axis);
        image_axis_dispose(&sink->y_axis);
    }
    if (pixels) *pixels = sink->pixels;
    else free(sink->pixels);
    if (w) *w = sink->output_w;
    if (h) *h = sink->output_h;
    sink->pixels = NULL;
    return 1;
}

static void image_sink_dispose(ImageSink *sink) {
    if (!sink) return;
    free(sink->source_row);
    free(sink->horizontal);
    free(sink->vertical);
    image_axis_dispose(&sink->x_axis);
    image_axis_dispose(&sink->y_axis);
    free(sink->pixels);
    memset(sink, 0, sizeof(*sink));
}

static int load_psp_jpeg_420_thumb(const unsigned char *data, size_t len,
                                   uint32_t **pixels, int *outw, int *outh,
                                   int max_w, int max_h) {
    int width = 0, height = 0, rc, created = 0;
    size_t rgba_bytes;
    unsigned char *rgba = NULL;
    ImageSink sink;
    int result = 0;

    if (!image_jpeg_420_info(data, len, &width, &height)) return 0;
    if (!image_psp_jpeg_init()) return -1;
    rgba_bytes = (size_t)width * (size_t)height * 4U;
    rgba = (unsigned char *)malloc(rgba_bytes);
    if (!rgba) {
        image_set_error("Media Engine JPEG output allocation failed (%lu bytes)",
                        (unsigned long)rgba_bytes);
        return -1;
    }
    rc = sceJpegCreateMJpeg(width, height);
    if (rc < 0) {
        image_set_error("Media Engine JPEG context create failed: 0x%08X", (unsigned int)rc);
        goto done;
    }
    created = 1;
    image_report_activity("Media Engine JPEG decode");
    rc = sceJpegDecodeMJpeg((u8 *)data, (SceSize)len, rgba, 0);
    if (rc < 0) {
        image_set_error("Media Engine JPEG decode failed: 0x%08X", (unsigned int)rc);
        goto done;
    }
    if (((unsigned int)rc >> 16) != (unsigned int)width ||
        ((unsigned int)rc & 0xFFFFU) != (unsigned int)height) {
        image_set_error("Media Engine JPEG dimensions mismatch: %dx%d != %dx%d",
                        (int)((unsigned int)rc >> 16), (int)((unsigned int)rc & 0xFFFFU),
                        width, height);
        goto done;
    }

    image_report_activity("Resizing thumbnail");
    memset(&sink, 0, sizeof(sink));
    if (!image_sink_init(&sink, width, height, max_w, max_h)) goto done;
    for (int y = 0; y < height; ++y) {
        const unsigned char *row = rgba + (size_t)y * (size_t)width * 4U;
        for (int x = 0; x < width; ++x) {
            const unsigned char *q = row + (size_t)x * 4U;
            image_sink_put(&sink, x, y, q[0], q[1], q[2], q[3]);
        }
    }
    result = image_sink_finish(&sink, pixels, outw, outh);
    image_sink_dispose(&sink);
    if (result) g_image_error[0] = 0;

done:
    if (created) {
        int delete_rc = sceJpegDeleteMJpeg();
        if (delete_rc < 0 && result) {
            if (pixels && *pixels) { free(*pixels); *pixels = NULL; }
            if (outw) *outw = 0;
            if (outh) *outh = 0;
            image_set_error("Media Engine JPEG context delete failed: 0x%08X",
                            (unsigned int)delete_rc);
            result = 0;
        }
    }
    free(rgba);
    return result ? 1 : -1;
}

static jmp_buf g_jpeg_jmp;
static void jpeg_error_exit(j_common_ptr cinfo) {
    (void)cinfo;
    longjmp(g_jpeg_jmp, 1);
}

static int load_jpeg_mem(const unsigned char *data, size_t len,
                         uint32_t **pixels, int *outw, int *outh,
                         int max_w, int max_h) {
    struct jpeg_decompress_struct *c =
        (struct jpeg_decompress_struct *)calloc(1, sizeof(struct jpeg_decompress_struct));
    struct jpeg_error_mgr base;
    ImageSink *sink = (ImageSink *)calloc(1, sizeof(ImageSink));
    unsigned char * volatile row = NULL;
    volatile int created = 0;
    if (!c || !sink) {
        free(c);
        free(sink);
        image_set_error("JPEG decode state allocation failed");
        return 0;
    }
    c->err = jpeg_std_error(&base);
    base.error_exit = jpeg_error_exit;
    if (setjmp(g_jpeg_jmp)) {
        free((void *)row);
        image_sink_dispose(sink);
        if (created) jpeg_destroy_decompress(c);
        free(c);
        free(sink);
        image_set_error("JPEG decoder signalled an error");
        return 0;
    }
    jpeg_create_decompress(c);
    created = 1;
    jpeg_mem_src(c, data, len);
    if (jpeg_read_header(c, TRUE) != JPEG_HEADER_OK) {
        image_set_error("JPEG header rejected");
        jpeg_destroy_decompress(c);
        free(c);
        free(sink);
        return 0;
    }
    c->out_color_space = JCS_RGB;
    c->scale_num = 1;
    c->scale_denom = 1;
    /* Decode at up to roughly 4x the requested size before area filtering (libjpeg's IDCT scaling
     * halves the decode work and memory per step). Avoids enlarging libjpeg's coarse 1/8 thumbnail.
     * With no size requested (max 0x0) the image is decoded at full size: scale_denom stays 1. */
    if (max_w > 0 && max_h > 0) {
        while (c->scale_denom < 8 &&
               (c->image_width / c->scale_denom > (unsigned int)max_w * 4U ||
                c->image_height / c->scale_denom > (unsigned int)max_h * 4U))
            c->scale_denom *= 2;
    }
    jpeg_start_decompress(c);
    if (c->output_width == 0 || c->output_height == 0) {
        image_set_error("JPEG has no pixels");
        jpeg_abort_decompress(c);
        jpeg_destroy_decompress(c);
        free(c);
        free(sink);
        return 0;
    }
    if (!image_sink_init(sink, (int)c->output_width, (int)c->output_height, max_w, max_h)) {
        jpeg_abort_decompress(c);
        jpeg_destroy_decompress(c);
        free(c);
        free(sink);
        return 0;
    }
    row = (unsigned char *)malloc((size_t)c->output_width * 3U);
    if (!row) {
        image_set_error("JPEG scanline allocation failed");
        image_sink_dispose(sink);
        jpeg_abort_decompress(c);
        jpeg_destroy_decompress(c);
        free(c);
        free(sink);
        return 0;
    }
    while (c->output_scanline < c->output_height) {
        JSAMPROW r = (JSAMPROW)row;
        jpeg_read_scanlines(c, &r, 1);
        {
            int y = (int)c->output_scanline - 1;
            for (int x = 0; x < (int)c->output_width; ++x) {
                unsigned char *q = (unsigned char *)row + (size_t)x * 3U;
                image_sink_put(sink, x, y, q[0], q[1], q[2], 255U);
            }
        }
    }
    free((void *)row);
    row = NULL;
    jpeg_finish_decompress(c);
    jpeg_destroy_decompress(c);
    free(c);
    if (!image_sink_finish(sink, pixels, outw, outh)) {
        image_sink_dispose(sink);
        free(sink);
        image_set_error("JPEG output finalization failed");
        return 0;
    }
    free(sink);
    g_image_error[0] = 0;
    return 1;
}

static void png_read_mem(png_structp png, png_bytep out, png_size_t n) {
    PngMem *m = (PngMem *)png_get_io_ptr(png);
    if (!m || m->pos + n > m->len) {
        png_error(png, "short read");
        return;
    }
    memcpy(out, m->p + m->pos, n);
    m->pos += n;
}

static int load_png_mem(const unsigned char *data, size_t len,
                        uint32_t **pixels, int *outw, int *outh,
                        int max_w, int max_h) {
    png_structp png;
    png_infop info;
    PngMem mem;
    png_bytep volatile row = NULL;
    ImageSink *sink = (ImageSink *)calloc(1, sizeof(ImageSink));
    png_uint_32 w, h;
    int depth, type, interlace;
    png_size_t rowbytes;
    /* Stage timers (microseconds, PSP system time): where a PNG decode spends its time. */
    unsigned int pt_start = sceKernelGetSystemTimeLow(), pt_mark;
    unsigned int pt_info = 0, pt_init = 0, pt_read = 0, pt_put = 0, pt_end = 0, pt_finish = 0;
    if (!sink) {
        image_set_error("PNG downscale state allocation failed");
        return 0;
    }
    if (len < 8 || png_sig_cmp((png_const_bytep)data, 0, 8)) {
        image_set_error("PNG signature rejected");
        free(sink);
        return 0;
    }
    png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) {
        image_set_error("PNG read struct allocation failed");
        free(sink);
        return 0;
    }
    info = png_create_info_struct(png);
    if (!info) {
        image_set_error("PNG info struct allocation failed");
        png_destroy_read_struct(&png, NULL, NULL);
        free(sink);
        return 0;
    }
    if (setjmp(png_jmpbuf(png))) {
        free((void *)row);
        image_sink_dispose(sink);
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        image_set_error("PNG decoder signalled an error");
        return 0;
    }
    mem.p = data; mem.len = len; mem.pos = 0;
    png_set_read_fn(png, &mem, png_read_mem);
    pt_mark = sceKernelGetSystemTimeLow();
    png_read_info(png, info);
    png_get_IHDR(png, info, &w, &h, &depth, &type, &interlace, NULL, NULL);
    if (interlace != PNG_INTERLACE_NONE) {
        image_set_error("PNG interlaced image is unsupported");
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        return 0;
    }
    if (w == 0 || h == 0 || w > IMAGE_MAX_DIMENSION || h > IMAGE_MAX_DIMENSION) {
        image_set_error("PNG source dimensions rejected: %lux%lu", (unsigned long)w, (unsigned long)h);
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        return 0;
    }
    png_set_strip_16(png);
    {
        int has_trns = png_get_valid(png, info, PNG_INFO_tRNS) != 0;
        if (type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
        if (type == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(png);
        if (has_trns) png_set_tRNS_to_alpha(png);
        if (type == PNG_COLOR_TYPE_GRAY || type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
        if (!has_trns && (type == PNG_COLOR_TYPE_RGB || type == PNG_COLOR_TYPE_GRAY ||
                          type == PNG_COLOR_TYPE_PALETTE))
            png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
    }
    png_read_update_info(png, info);
    pt_info = sceKernelGetSystemTimeLow() - pt_mark;
    rowbytes = png_get_rowbytes(png, info);
    if (rowbytes < (png_size_t)w * 4U) {
        image_set_error("PNG RGBA row is shorter than expected");
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        return 0;
    }
    pt_mark = sceKernelGetSystemTimeLow();
    if (!image_sink_init(sink, (int)w, (int)h, max_w, max_h)) {
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        return 0;
    }
    pt_init = sceKernelGetSystemTimeLow() - pt_mark;
    row = (png_bytep)malloc(rowbytes);
    if (!row) {
        image_set_error("PNG row allocation failed");
        image_sink_dispose(sink);
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        return 0;
    }
    for (png_uint_32 sy = 0; sy < h; ++sy) {
        unsigned int t_a = sceKernelGetSystemTimeLow(), t_b, t_c;
        png_read_row(png, (png_bytep)row, NULL);
        t_b = sceKernelGetSystemTimeLow();
        for (png_uint_32 sx = 0; sx < w; ++sx) {
            unsigned char *q = (unsigned char *)row + (size_t)sx * 4U;
            image_sink_put(sink, (int)sx, (int)sy, q[0], q[1], q[2], q[3]);
        }
        t_c = sceKernelGetSystemTimeLow();
        pt_read += t_b - t_a;
        pt_put += t_c - t_b;
    }
    free((void *)row);
    row = NULL;
    pt_mark = sceKernelGetSystemTimeLow();
    png_read_end(png, NULL);
    png_destroy_read_struct(&png, &info, NULL);
    pt_end = sceKernelGetSystemTimeLow() - pt_mark;
    pt_mark = sceKernelGetSystemTimeLow();
    image_sink_finish(sink, pixels, outw, outh);
    pt_finish = sceKernelGetSystemTimeLow() - pt_mark;
    free(sink);
    g_image_error[0] = 0;
#define PNG_MS(v) (unsigned)((v) / 1000U), (unsigned)(((v) % 1000U) / 100U)
    {
        unsigned int total = sceKernelGetSystemTimeLow() - pt_start;
        nh_diag("PNG stages %lux%lu depth=%d type=%d bytes=%lu -> %dx%d: "
                "info=%u.%u init=%u.%u read_rows=%u.%u sink_put=%u.%u end=%u.%u finish=%u.%u total=%u.%u ms",
                (unsigned long)w, (unsigned long)h, depth, type, (unsigned long)len,
                outw ? *outw : 0, outh ? *outh : 0,
                PNG_MS(pt_info), PNG_MS(pt_init), PNG_MS(pt_read), PNG_MS(pt_put),
                PNG_MS(pt_end), PNG_MS(pt_finish), PNG_MS(total));
    }
#undef PNG_MS
    return 1;
}

/* tiny-webp's RGBA output is the bytes R,G,B,A in memory, which on the
 * little-endian PSP already is the 0xAABBGGRR word image_pack_pixel() builds.
 * The old in-place "conversion" pass rewrote every pixel with the identical
 * value (a full extra read+write over the image), so it is gone. */

/* Average a rectangular region of a single-channel plane. Tiny WebP
 * thumbnails are reduced as YUV before RGB conversion: this avoids converting
 * every decoded source pixel to RGBA and then feeding it through Lanczos. */
static unsigned int image_plane_box_average(const unsigned char *plane,
                                            int stride,
                                            int x0, int y0,
                                            int x1, int y1) {
    uint32_t sum = 0;
    unsigned int count = 0;
    for (int y = y0; y < y1; ++y) {
        const unsigned char *row = plane + (size_t)y * (size_t)stride;
        for (int x = x0; x < x1; ++x) {
            sum += row[x];
            ++count;
        }
    }
    return count ? (unsigned int)((sum + count / 2U) / count) : 0U;
}

static unsigned int image_clamp_u8(int value) {
    if (value < 0) return 0U;
    if (value > 255) return 255U;
    return (unsigned int)value;
}

/* Lossy WebP is 4:2:0. Its decoder can return the native Y/U/V planes; average
 * those planes into thumbnail-sized samples, then convert only the output
 * pixels. This is a single, explicit decode path: allocation or decode errors
 * are returned to the caller and are never retried through RGBA/Lanczos. */
static int image_webp_yuv_thumbnail(unsigned char *decoded,
                                    int source_w, int source_h,
                                    uint32_t **pixels, int *outw, int *outh,
                                    int max_w, int max_h) {
    unsigned char *plane_y = NULL, *plane_u = NULL, *plane_v = NULL;
    int luma_stride = 0, chroma_stride = 0;
    int target_w = 0, target_h = 0;
    uint32_t *output;
    int chroma_w, chroma_h;

    twp_unpack_yuv(decoded, source_w, source_h,
                   &plane_y, &plane_u, &plane_v, NULL,
                   &luma_stride, &chroma_stride, NULL);
    if (!plane_y || !plane_u || !plane_v || luma_stride <= 0 || chroma_stride <= 0) {
        image_set_error("WebP YUV plane unpack failed");
        return 0;
    }

    image_target_size(source_w, source_h, max_w, max_h, &target_w, &target_h);
    output = (uint32_t *)malloc((size_t)target_w * (size_t)target_h * sizeof(uint32_t));
    if (!output) {
        image_set_error("WebP thumbnail output allocation failed: %dx%d", target_w, target_h);
        return 0;
    }
    chroma_w = (source_w + 1) / 2;
    chroma_h = (source_h + 1) / 2;

    for (int dy = 0; dy < target_h; ++dy) {
        int sy0 = (int)((long long)dy * source_h / target_h);
        int sy1 = (int)((long long)(dy + 1) * source_h / target_h);
        int cy0, cy1;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        cy0 = sy0 >> 1;
        cy1 = (sy1 + 1) >> 1;
        if (cy1 <= cy0) cy1 = cy0 + 1;
        if (cy1 > chroma_h) cy1 = chroma_h;

        for (int dx = 0; dx < target_w; ++dx) {
            int sx0 = (int)((long long)dx * source_w / target_w);
            int sx1 = (int)((long long)(dx + 1) * source_w / target_w);
            int cx0, cx1;
            unsigned int yy, uu, vv;
            int ytmp, r, g, b;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            cx0 = sx0 >> 1;
            cx1 = (sx1 + 1) >> 1;
            if (cx1 <= cx0) cx1 = cx0 + 1;
            if (cx1 > chroma_w) cx1 = chroma_w;

            yy = image_plane_box_average(plane_y, luma_stride, sx0, sy0, sx1, sy1);
            uu = image_plane_box_average(plane_u, chroma_stride, cx0, cy0, cx1, cy1);
            vv = image_plane_box_average(plane_v, chroma_stride, cx0, cy0, cx1, cy1);

            /* Same BT.601 integer transform used by tiny-webp's RGBA path. */
            ytmp = (298 * (int)yy) >> 8;
            r = ytmp + ((409 * (int)vv) >> 8) - 223;
            g = ytmp - ((100 * (int)uu) >> 8) - ((208 * (int)vv) >> 8) + 135;
            b = ytmp + ((516 * (int)uu) >> 8) - 277;
            output[(size_t)dy * (size_t)target_w + (size_t)dx] =
                image_pack_pixel(image_clamp_u8(r), image_clamp_u8(g),
                                 image_clamp_u8(b), 255U);
        }
    }

    if (pixels) *pixels = output;
    else free(output);
    if (outw) *outw = target_w;
    if (outh) *outh = target_h;
    return 1;
}

/* Alpha-bearing thumbnail WebP stays on the RGBA path, but still avoids the
 * wide Lanczos kernel. Average premultiplied colour so transparent edge pixels
 * do not create colour fringes. */
static int image_webp_rgba_box_thumbnail(unsigned char *rgba,
                                         int source_w, int source_h,
                                         uint32_t **pixels, int *outw, int *outh,
                                         int max_w, int max_h) {
    int target_w = 0, target_h = 0;
    uint32_t *output;
    image_target_size(source_w, source_h, max_w, max_h, &target_w, &target_h);
    output = (uint32_t *)malloc((size_t)target_w * (size_t)target_h * sizeof(uint32_t));
    if (!output) {
        image_set_error("WebP RGBA thumbnail allocation failed: %dx%d", target_w, target_h);
        return 0;
    }
    for (int dy = 0; dy < target_h; ++dy) {
        int sy0 = (int)((long long)dy * source_h / target_h);
        int sy1 = (int)((long long)(dy + 1) * source_h / target_h);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int dx = 0; dx < target_w; ++dx) {
            int sx0 = (int)((long long)dx * source_w / target_w);
            int sx1 = (int)((long long)(dx + 1) * source_w / target_w);
            uint64_t sum_r = 0, sum_g = 0, sum_b = 0, sum_a = 0;
            unsigned int count;
            unsigned int a, r, g, b;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            for (int sy = sy0; sy < sy1; ++sy) {
                const unsigned char *row = rgba + ((size_t)sy * (size_t)source_w + (size_t)sx0) * 4U;
                for (int sx = sx0; sx < sx1; ++sx, row += 4) {
                    unsigned int pr = row[0], pg = row[1], pb = row[2], pa = row[3];
                    sum_r += pr * pa;
                    sum_g += pg * pa;
                    sum_b += pb * pa;
                    sum_a += pa;
                }
            }
            count = (unsigned int)((sx1 - sx0) * (sy1 - sy0));
            a = (unsigned int)((sum_a + count / 2U) / count);
            if (sum_a) {
                r = (unsigned int)((sum_r * 255U + sum_a / 2U) / sum_a);
                g = (unsigned int)((sum_g * 255U + sum_a / 2U) / sum_a);
                b = (unsigned int)((sum_b * 255U + sum_a / 2U) / sum_a);
            } else {
                r = g = b = 0U;
            }
            if (r > 255U) r = 255U;
            if (g > 255U) g = 255U;
            if (b > 255U) b = 255U;
            output[(size_t)dy * (size_t)target_w + (size_t)dx] =
                image_pack_pixel(r, g, b, a);
        }
    }
    if (pixels) *pixels = output;
    else free(output);
    if (outw) *outw = target_w;
    if (outh) *outh = target_h;
    return 1;
}

/* Primary WebP route: vp8fast (src/vp8fast.c) decodes to Y/U/V only; output is
 * produced straight from those planes (no RGBA intermediate, no un-needed
 * loop filter when the result is shrunk a lot). Returns 1 = done, 0 = hard
 * failure (error set), -1 = not applicable / unsupported -> use tiny-webp. */
static int load_webp_fast(const unsigned char *data, size_t len,
                          uint32_t **pixels, int *outw, int *outh,
                          int max_w, int max_h) {
    Vp8WebpInfo info;
    Vp8Frame f;
    int tw = 0, th = 0, skip_lf, thumbnail;
    unsigned int t0, codec_ms, resize_ms = 0;
    uint32_t *out;
    const char *path;

    if (!vp8f_webp_info(data, len, &info)) return -1;
    if (info.has_alpha || info.animated || info.lossless || !info.vp8) return -1;
    if (info.width <= 0 || info.height <= 0 ||
        info.width > IMAGE_MAX_WEBP_DIMENSION || info.height > IMAGE_MAX_WEBP_DIMENSION) {
        image_set_error("WebP dimensions rejected: %dx%d", info.width, info.height);
        return 0;
    }
    thumbnail = (max_w > 0 && max_h > 0 && max_w <= 96 && max_h <= 96);
    image_target_size(info.width, info.height, max_w, max_h, &tw, &th);
    /* Deblocking is invisible after a >=3x reduction (and in thumbnails). */
    skip_lf = thumbnail || (info.width >= 3 * tw && info.height >= 3 * th);

    t0 = nh_ms();
    if (!vp8f_decode(info.vp8, info.vp8_size, skip_lf, &f)) {
        const char *e = vp8f_error();
        if (strstr(e, "allocation failed")) {
            image_set_error("WebP %s", e);
            return 0;
        }
        nh_diag("WEBP vp8fast declined (%s); using tiny-webp", e);
        return -1;
    }
    codec_ms = nh_ms() - t0;
    image_target_size(f.width, f.height, max_w, max_h, &tw, &th);
    t0 = nh_ms();
    out = (uint32_t *)malloc((size_t)tw * (size_t)th * sizeof(uint32_t));
    if (!out) {
        vp8f_free(&f);
        image_set_error("WebP output allocation failed: %dx%d", tw, th);
        return 0;
    }
    if (tw == f.width && th == f.height) {
        vp8f_to_native(&f, 0, f.height, out, tw);
        path = "VP8FAST-native";
    } else {
        int cw = (f.width + 1) / 2, ch = (f.height + 1) / 2;
        size_t plane = (size_t)tw * (size_t)th;
        uint8_t *planes = (uint8_t *)malloc(plane * 3U);
        int ok = planes != NULL;
        if (ok) ok = imgscale_plane(f.y, f.y_stride, f.width, f.height, planes, tw, tw, th, IMGSCALE_AUTO) &&
                     imgscale_plane_e(f.u, f.uv_stride, cw, ch, planes + plane, tw, tw, th, IMGSCALE_AUTO,
                                      (float)f.width * 0.5f, (float)f.height * 0.5f, NULL) &&
                     imgscale_plane_e(f.v, f.uv_stride, cw, ch, planes + 2 * plane, tw, tw, th, IMGSCALE_AUTO,
                                      (float)f.width * 0.5f, (float)f.height * 0.5f, NULL);
        vp8f_free(&f);
        if (!ok) {
            free(planes);
            free(out);
            image_set_error("WebP resize workspace allocation failed");
            return 0;
        }
        for (int y = 0; y < th; ++y)
            vp8f_yuv444_row_to_native(planes + (size_t)y * tw, planes + plane + (size_t)y * tw,
                                      planes + 2 * plane + (size_t)y * tw,
                                      out + (size_t)y * tw, tw);
        free(planes);
        path = (info.width >= 3 * tw && info.height >= 3 * th) ? "VP8FAST-YUV-box" : "VP8FAST-YUV-lanczos";
    }
    vp8f_free(&f);
    resize_ms = nh_ms() - t0;
    nh_diag("WEBP stages codec=%ums resize=%ums src=%dx%d out=%dx%d path=%s loop-filter=%s",
            codec_ms, resize_ms, info.width, info.height, tw, th, path, skip_lf ? "off" : "on");
    if (pixels) *pixels = out; else free(out);
    if (outw) *outw = tw;
    if (outh) *outh = th;
    g_image_error[0] = 0;
    return 1;
}

static int load_webp_mem(const unsigned char *data, size_t len,
                         uint32_t **pixels, int *outw, int *outh,
                         int max_w, int max_h) {
    int w = 0, h = 0, lossless = 0, alpha = 0;
    unsigned char *decoded = NULL;
    unsigned int info_t0, codec_t0, resize_t0;
    unsigned int info_ms, codec_ms, resize_ms = 0;
    int thumbnail = (max_w > 0 && max_h > 0 && max_w <= 96 && max_h <= 96);
    int flags = 0;

    if (len < 16 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WEBP", 4) != 0) return 0;
#ifndef NH_NO_VP8FAST
    {
        int fast = load_webp_fast(data, len, pixels, outw, outh, max_w, max_h);
        if (fast >= 0) return fast;
    }
#endif
    info_t0 = nh_ms();
    if (!twp_get_info_from_memory((void *)data, (int)len, &w, &h, &lossless, &alpha)) {
        image_set_error("WebP header/info parse failed");
        return 0;
    }
    info_ms = nh_ms() - info_t0;
    if (lossless) {
        image_set_error("WebP is lossless and this decoder path rejects lossless input");
        return 0;
    }
    if (w <= 0 || h <= 0 || w > IMAGE_MAX_WEBP_DIMENSION || h > IMAGE_MAX_WEBP_DIMENSION) {
        image_set_error("WebP dimensions rejected: %dx%d", w, h);
        return 0;
    }

    /* Loop filtering is expensive and is not visually useful at 96px gallery
     * thumbnail size. It remains enabled for full-resolution reader images. */
    if (thumbnail) flags = twp_FLAG_SKIP_LOOP_FILTER;

    codec_t0 = nh_ms();
    if (thumbnail && !alpha) {
        int decoded_w = w, decoded_h = h;
        decoded = twp_read_from_memory((void *)data, (int)len,
                                       &decoded_w, &decoded_h,
                                       twp_FORMAT_YUV, flags);
        codec_ms = nh_ms() - codec_t0;
        if (!decoded) {
            image_set_error("WebP YUV thumbnail decode failed");
            return 0;
        }
        resize_t0 = nh_ms();
        if (!image_webp_yuv_thumbnail(decoded, decoded_w, decoded_h,
                                      pixels, outw, outh, max_w, max_h)) {
            free(decoded);
            return 0;
        }
        resize_ms = nh_ms() - resize_t0;
        nh_diag("WEBP stages info=%ums codec=%ums resize=%ums src=%dx%d out=%dx%d path=YUV-box loop-filter=off",
                info_ms, codec_ms, resize_ms, decoded_w, decoded_h,
                outw ? *outw : 0, outh ? *outh : 0);
        free(decoded);
        g_image_error[0] = 0;
        return 1;
    }

    decoded = twp_read_from_memory((void *)data, (int)len,
                                   &w, &h, twp_FORMAT_RGBA, flags);
    codec_ms = nh_ms() - codec_t0;
    if (!decoded) {
        image_set_error("WebP RGBA pixel decode failed");
        return 0;
    }

    if (thumbnail) {
        resize_t0 = nh_ms();
        if (!image_webp_rgba_box_thumbnail(decoded, w, h,
                                           pixels, outw, outh, max_w, max_h)) {
            free(decoded);
            return 0;
        }
        resize_ms = nh_ms() - resize_t0;
        free(decoded);
        nh_diag("WEBP stages info=%ums codec=%ums resize=%ums src=%dx%d out=%dx%d path=RGBA-box loop-filter=off",
                info_ms, codec_ms, resize_ms, w, h,
                outw ? *outw : 0, outh ? *outh : 0);
        g_image_error[0] = 0;
        return 1;
    }

    /* Full-resolution WebP keeps the original quality-oriented output path.
     * When no scale is requested, convert the RGBA buffer in place to avoid
     * allocating a second full-size image. */
    {
        int target_w, target_h;
        image_target_size(w, h, max_w, max_h, &target_w, &target_h);
        if (target_w == w && target_h == h) {
            uint32_t *out = (uint32_t *)decoded;
            if (pixels) *pixels = out;
            else free(out);
            if (outw) *outw = w;
            if (outh) *outh = h;
            g_image_error[0] = 0;
            nh_diag("WEBP stages info=%ums codec=%ums resize=0ms src=%dx%d out=%dx%d path=RGBA-native",
                    info_ms, codec_ms, w, h, w, h);
            return 1;
        }
    }

    {
        ImageSink *sink = (ImageSink *)calloc(1, sizeof(ImageSink));
        if (!sink) {
            free(decoded);
            image_set_error("WebP downscale state allocation failed");
            return 0;
        }
        resize_t0 = nh_ms();
        if (!image_sink_init(sink, w, h, max_w, max_h)) {
            free(decoded);
            free(sink);
            return 0;
        }
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                unsigned char *q = decoded + ((size_t)y * (size_t)w + (size_t)x) * 4U;
                image_sink_put(sink, x, y, q[0], q[1], q[2], q[3]);
            }
        }
        free(decoded);
        if (!image_sink_finish(sink, pixels, outw, outh)) {
            free(sink);
            return 0;
        }
        resize_ms = nh_ms() - resize_t0;
        free(sink);
        nh_diag("WEBP stages info=%ums codec=%ums resize=%ums src=%dx%d out=%dx%d path=RGBA-Lanczos loop-filter=on",
                info_ms, codec_ms, resize_ms, w, h,
                outw ? *outw : 0, outh ? *outh : 0);
    }
    g_image_error[0] = 0;
    return 1;
}

static int read_file(const char *path, unsigned char **data, size_t *len) {
    FILE *fp = fopen(path, "rb");
    long n;
    unsigned char *p;
    if (!fp) return 0;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (n <= 0 || n > 14 * 1024 * 1024) {
        fclose(fp);
        return 0;
    }
    p = (unsigned char *)malloc((size_t)n);
    if (!p) {
        fclose(fp);
        return 0;
    }
    if (fread(p, 1, (size_t)n, fp) != (size_t)n) {
        free(p);
        fclose(fp);
        return 0;
    }
    fclose(fp);
    *data = p;
    *len = (size_t)n;
    return 1;
}

/* ------------------------------------------------------------------------
 * Media Engine offload (src/me_host.c, src/mecodec.c)
 *
 * Eligible images (lossy WebP without alpha, baseline JPEG) can be decoded,
 * resized and colour-converted completely on the ME. image_async_begin() lets
 * a caller keep the CPU busy with another image meanwhile; plain
 * image_load_memory() also uses the ME (and waits politely) when measurements
 * say it is not slower than the CPU. An image the ME can decode is never
 * handed to the CPU. If the ME job cannot get its buffers the load fails with
 * an "out of memory" error (image_last_error()), which the reader recovers from
 * by evicting cache and then asking for a smaller output.
 * ---------------------------------------------------------------------- */
struct ImageAsync {
    MeTicket *ticket;
    int tw, th;
    double mpx;
};


static int image_me_plan(const unsigned char *data, size_t len, int max_w, int max_h,
                         MeProbe *probe, int *tw, int *th, int *opt) {
    if (!mecodec_probe(data, len, probe)) return 0;
    if (probe->w < 1 || probe->h < 1) return 0;
    if (probe->kind == MECODEC_WEBP && (probe->w > IMAGE_MAX_WEBP_DIMENSION || probe->h > IMAGE_MAX_WEBP_DIMENSION))
        return 0;
    if (probe->w > IMAGE_MAX_DIMENSION || probe->h > IMAGE_MAX_DIMENSION) return 0;
    image_target_size(probe->w, probe->h, max_w, max_h, tw, th);
    if (probe->kind == MECODEC_WEBP) {
        int thumbnail = (max_w > 0 && max_h > 0 && max_w <= 96 && max_h <= 96);
        *opt = thumbnail || (probe->w >= 3 * *tw && probe->h >= 3 * *th);
    } else {
        *opt = (*tw < probe->w || *th < probe->h) ? jpegf_pick_denom(probe->w, probe->h, *tw, *th) : 1;
    }
    return 1;
}

int image_me_wanted(const unsigned char *data, size_t len, int max_w, int max_h) {
    MeProbe probe;
    int tw, th, opt;
    if (!data || !len || !me_active()) return 0;
    return image_me_plan(data, len, max_w, max_h, &probe, &tw, &th, &opt);
}

ImageAsync *image_async_begin(const unsigned char *data, size_t len, int max_w, int max_h) {
    MeProbe probe;
    int tw, th, opt;
    ImageAsync *a;
    MeTicket *t;
    if (!data || !len) return NULL;
    if (!me_active() || me_busy()) return NULL;
    if (!image_me_plan(data, len, max_w, max_h, &probe, &tw, &th, &opt)) return NULL;
    t = me_job_begin(&probe, data, len, tw, th, opt);
    if (!t) {
        const char *oom = me_begin_oom_text();
        if (oom) image_set_error("%s", oom);   /* recoverable: the caller frees memory or asks for less */
        return NULL;
    }
    a = (ImageAsync *)malloc(sizeof(*a));
    if (!a) {
        /* cannot track the job: wait it out so its buffers are released */
        uint32_t *px = NULL;
        const char *e = NULL;
        while (me_job_poll(t, &px, &e) == 0) sceKernelDelayThread(1000);
        free(px);
        image_set_error("ME out of memory: job tracking record allocation failed");
        return NULL;
    }
    a->ticket = t;
    a->tw = tw;
    a->th = th;
    a->mpx = (double)probe.w * (double)probe.h / 1e6;
    nh_diag("ME job started kind=%s src=%dx%d out=%dx%d opt=%d",
            probe.kind == MECODEC_WEBP ? "webp" : "jpeg", probe.w, probe.h, tw, th, opt);
    return a;
}

int image_async_poll(ImageAsync *a, uint32_t **pixels, int *w, int *h) {
    const char *err = NULL;
    uint32_t *px = NULL;
    int r;
    if (!a) return -1;
    r = me_job_poll(a->ticket, &px, &err);
    if (r == 0) return 0;
    if (r < 0) nh_fatal("ME: unexpected poll result %d (%s)", r, err ? err : "no text");   /* me_host.c is already fatal on every failure */
    nh_diag("ME job ok in %ums (%.1f ms/Mpx)", me_last_job_ms(),
            (double)me_last_job_ms() / (a->mpx > 0.0 ? a->mpx : 1.0));
    if (pixels) *pixels = px; else free(px);
    if (w) *w = a->tw;
    if (h) *h = a->th;
    g_image_error[0] = 0;
    free(a);
    return 1;
}

/* Synchronous use of the ME from image_load_memory(). Returns 1 = decoded,
 * 0 = not for the ME: a format it cannot decode (PNG, progressive JPEG, ...) or the ME is busy with
 * another job (the caller then uses the CPU), -1 = the ME could not get memory for the job (error
 * set, recoverable; there is no CPU fallback for an image the ME can decode). A job that was started
 * and then fails on the ME still crashes the app (nh_fatal in me_host.c). */
static int image_try_me_sync(const unsigned char *data, size_t len, uint32_t **pixels, int *w, int *h,
                             int max_w, int max_h) {
    ImageAsync *a;
    int r;
    if (!image_me_wanted(data, len, max_w, max_h)) return 0;
    if (me_busy()) {
        /* Another job (the thumbnail batch keeps at most one in flight) owns the ME right now: use the CPU
         * for this image. This is only for contention. A job that was started and failed never reaches
         * here: me_host.c crashes the app on any ME failure. */
        nh_diag("ME busy with another job; decoding this image on the CPU");
        return 0;
    }
    a = image_async_begin(data, len, max_w, max_h);
    if (!a) {
        if (me_begin_oom_text() || strstr(image_last_error(), "out of memory")) return -1;
        nh_fatal("ME: could not start a decode job");
    }
    image_report_activity("Decoding on Media Engine");
    while ((r = image_async_poll(a, pixels, w, h)) == 0) sceKernelDelayThread(1000);
    return r > 0 ? 1 : -1;
}

/* One-line description of a JPEG's structure, logged when the firmware
 * (sceJpeg) decoder rejects a file so the cause can be identified from logs. */
static void image_jpeg_diag(const unsigned char *data, size_t len) {
    size_t pos = 2;
    int sof = -1, w = 0, h = 0, nc = 0, dri = 0, dqt = 0, dht = 0, app = 0;
    unsigned int samp[3] = {0, 0, 0};
    while (pos + 4 <= len) {
        unsigned int marker;
        size_t seg;
        while (pos < len && data[pos] != 0xFF) ++pos;
        while (pos < len && data[pos] == 0xFF) ++pos;
        if (pos >= len) break;
        marker = data[pos++];
        if (marker == 0xD9 || marker == 0xDA) break;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (pos + 2 > len) break;
        seg = ((size_t)data[pos] << 8) | data[pos + 1];
        if (seg < 2 || seg > len - pos) break;
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC && seg >= 8) {
            const unsigned char *p = data + pos + 2;
            sof = (int)marker; h = (p[1] << 8) | p[2]; w = (p[3] << 8) | p[4]; nc = p[5];
            for (int i = 0; i < nc && i < 3 && seg >= (size_t)(8 + 3 * (i + 1)); ++i) samp[i] = p[7 + 3 * i];
        } else if (marker == 0xDD && seg >= 4) dri = (data[pos + 2] << 8) | data[pos + 3];
        else if (marker == 0xDB) ++dqt;
        else if (marker == 0xC4) ++dht;
        else if (marker >= 0xE0 && marker <= 0xEF) ++app;
        pos += seg;
    }
    nh_diag("JPEG structure: bytes=%lu SOF=0x%02X %dx%d comps=%d sampling=%02X/%02X/%02X restart=%d DQT=%d DHT=%d APPn=%d",
            (unsigned long)len, sof < 0 ? 0 : sof, w, h, nc, samp[0], samp[1], samp[2], dri, dqt, dht, app);
}

static int image_load_memory_impl(const unsigned char *data, size_t len,
                                  uint32_t **pixels, int *w, int *h,
                                  int max_w, int max_h) {
    if (pixels) *pixels = NULL;
    if (w) *w = 0;
    if (h) *h = 0;
    g_image_error[0] = 0;
    if (!data || !len) {
        image_set_error("no input bytes");
        return 0;
    }
    {
        int me = image_try_me_sync(data, len, pixels, w, h, max_w, max_h);
        if (me != 0) return me > 0;
    }
    if (len >= 2 && data[0] == 0xFF && data[1] == 0xD8) {
        /* The firmware's sceJpeg shares the Media Engine with the custom core
         * and stops working once the core has taken it over. */
        if (!me_active() && max_w > 0 && max_h > 0 && max_w <= 128 && max_h <= 128) {
            int me_result = load_psp_jpeg_420_thumb(data, len, pixels, w, h, max_w, max_h);
            if (me_result > 0) return 1;
            if (me_result < 0) {
                /* Seen in the field: 0x80650020 on ordinary thumbnails. Describe the file. */
                nh_diag("sceJpeg failed: %s", image_last_error());
                image_jpeg_diag(data, len);
                return 0;
            }
        }
        image_report_activity("Decoding JPEG (CPU)");
        image_set_error("JPEG decoder failed");
        return load_jpeg_mem(data, len, pixels, w, h, max_w, max_h);
    }
    if (len >= 8 && !png_sig_cmp(data, 0, 8)) {
        image_report_activity("Decoding PNG");
        image_set_error("PNG decoder failed");
        return load_png_mem(data, len, pixels, w, h, max_w, max_h);
    }
    if (len >= 16 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) {
        image_report_activity("Decoding WebP");
        image_set_error("WebP decoder failed");
        return load_webp_mem(data, len, pixels, w, h, max_w, max_h);
    }
    if (len >= 6 && (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0)) {
        image_set_error("GIF format detected but GIF decoding is not implemented");
        return 0;
    }
    image_set_error("unknown image signature");
    return 0;
}

/* Source dimensions of any format this app decodes, from the header alone. */
int image_source_size(const unsigned char *data, size_t len, int *w, int *h) {
    int sw = 0, sh = 0;
    if (!data || len < 12) return 0;
    if (data[0] == 0xFF && data[1] == 0xD8) {
        size_t pos = 2;
        while (pos + 4 <= len) {
            unsigned int marker;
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
            if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
                if (seg < 8) return 0;
                sh = (data[pos + 3] << 8) | data[pos + 4];
                sw = (data[pos + 5] << 8) | data[pos + 6];
                break;
            }
            pos += seg;
        }
    } else if (len >= 24 && !png_sig_cmp((png_const_bytep)data, 0, 8)) {
        unsigned long pw = ((unsigned long)data[16] << 24) | ((unsigned long)data[17] << 16) |
                           ((unsigned long)data[18] << 8) | data[19];
        unsigned long ph = ((unsigned long)data[20] << 24) | ((unsigned long)data[21] << 16) |
                           ((unsigned long)data[22] << 8) | data[23];
        if (pw > IMAGE_MAX_DIMENSION || ph > IMAGE_MAX_DIMENSION) return 0;
        sw = (int)pw; sh = (int)ph;
    } else if (memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) {
        int lossless = 0, alpha = 0;
        if (!twp_get_info_from_memory((void *)data, (int)len, &sw, &sh, &lossless, &alpha)) return 0;
    }
    if (sw <= 0 || sh <= 0) return 0;
    if (w) *w = sw;
    if (h) *h = sh;
    return 1;
}

/* Decode at `scale_permille`/1000 of the source's linear size (1000 = full size). Used by the reader's
 * out-of-memory ladder; the same decoder as a full-size load runs, only its output is smaller. */
int image_load_memory_scaled(const unsigned char *data, size_t len,
                             uint32_t **pixels, int *w, int *h, int scale_permille) {
    int sw = 0, sh = 0, mw = 0, mh = 0;
    if (scale_permille < 1000 && image_source_size(data, len, &sw, &sh)) {
        mw = (int)(((long long)sw * scale_permille + 500) / 1000);
        mh = (int)(((long long)sh * scale_permille + 500) / 1000);
        if (mw < 1) mw = 1;
        if (mh < 1) mh = 1;
    }
    return image_load_memory(data, len, pixels, w, h, mw, mh);
}

int image_load_memory(const unsigned char *data, size_t len,
                      uint32_t **pixels, int *w, int *h,
                      int max_w, int max_h) {
    unsigned int t0 = nh_ms();
    int ok;
    nh_diag("DECODE start type=%s bytes=%lu max=%dx%d cpu=%d bus=%d",
            image_detect_type(data, len), (unsigned long)len, max_w, max_h,
            scePowerGetCpuClockFrequency(), scePowerGetBusClockFrequency());
    memprof_mark("image-decode-enter");
    ok = image_load_memory_impl(data, len, pixels, w, h, max_w, max_h);
    if (ok) {
        nh_diag("DECODE ok in %ums -> %dx%d (%lu KB of pixels) exit-clock=%d/%d",
                nh_ms() - t0, w ? *w : 0, h ? *h : 0,
                (unsigned long)((w && h) ? ((size_t)*w * (size_t)*h * 4 / 1024) : 0),
                scePowerGetCpuClockFrequency(), scePowerGetBusClockFrequency());
    } else {
        nh_diag("DECODE FAILED in %ums: %s exit-clock=%d/%d", nh_ms() - t0,
                image_last_error(), scePowerGetCpuClockFrequency(),
                scePowerGetBusClockFrequency());
    }
    nh_diag_mem("after-decode");
    memprof_mark(ok ? "image-decode-success" : "image-decode-failed");
    return ok;
}

int image_load_fit(const char *path, uint32_t **pixels, int *w, int *h) {
    unsigned char *d = NULL;
    size_t n = 0;
    int ok;
    if (!read_file(path, &d, &n)) return 0;
    ok = image_load_memory(d, n, pixels, w, h, 480, 272);
    free(d);
    return ok;
}

void image_free(uint32_t *pixels) {
    /* Invalidate the cached viewport before an allocator can reuse this
     * source pointer for a different decoded image. */
    ui_bitmap_scale_cache_invalidate();
    free(pixels);
}
