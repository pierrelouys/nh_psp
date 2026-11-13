#include "app.h"
#include "memprof.h"
#include <stdarg.h>
#include <jpeglib.h>
#include <png.h>
#include <gif_lib.h>
#include <setjmp.h>
#include <math.h>
#include "../third_party/tiny_webp.h"

typedef struct { const unsigned char *p; size_t len, pos; } PngMem;

typedef struct {
    int source_size, dest_size;
    int *start;
    int *count;
    int16_t *weights; /* signed Q14 Lanczos-3 coefficients */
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
    ImageAxis x_axis, y_axis;
} ImageSink;

#define IMAGE_MAX_PIXELS 2400000UL
#define IMAGE_MAX_DIMENSION 4096
#define IMAGE_FILTER_ONE 16384
#define IMAGE_FILTER_RING 8

static char g_image_error[256];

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
    while ((unsigned long long)w * (unsigned long long)h > IMAGE_MAX_PIXELS) {
        w = (w + 1) / 2;
        h = (h + 1) / 2;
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

static double image_sinc(double x) {
    const double pi = 3.14159265358979323846;
    if (x > -1.0e-9 && x < 1.0e-9) return 1.0;
    return sin(pi * x) / (pi * x);
}

static double image_lanczos3(double x) {
    x = fabs(x);
    if (x >= 3.0) return 0.0;
    return image_sinc(x) * image_sinc(x / 3.0);
}

static void image_axis_dispose(ImageAxis *axis) {
    if (!axis) return;
    free(axis->start);
    free(axis->count);
    free(axis->weights);
    memset(axis, 0, sizeof(*axis));
}

/* Build a normalized, edge-aware Lanczos-3 low-pass filter for each output
 * sample. The kernel widens with the reduction ratio, suppressing aliasing
 * while retaining substantially more detail than a box/area average. */
static int image_axis_init(ImageAxis *axis, int source_size, int dest_size) {
    double scale;
    size_t total = 0;
    if (!axis || source_size <= 0 || dest_size <= 0 || dest_size > source_size) return 0;
    memset(axis, 0, sizeof(*axis));
    axis->source_size = source_size;
    axis->dest_size = dest_size;
    axis->start = (int *)malloc((size_t)dest_size * sizeof(int));
    axis->count = (int *)malloc((size_t)dest_size * sizeof(int));
    if (!axis->start || !axis->count) goto fail;
    if (source_size == dest_size) {
        axis->weights = (int16_t *)malloc((size_t)dest_size * sizeof(int16_t));
        if (!axis->weights) goto fail;
        for (int d = 0; d < dest_size; ++d) {
            axis->start[d] = d;
            axis->count[d] = 1;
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
        if (total > (size_t)-1 - (size_t)axis->count[d]) goto fail;
        total += (size_t)axis->count[d];
    }
    if (!total || total > (size_t)-1 / sizeof(int16_t)) goto fail;
    axis->weights = (int16_t *)malloc(total * sizeof(int16_t));
    if (!axis->weights) goto fail;
    axis->total = total;

    {
        size_t offset = 0;
        for (int d = 0; d < dest_size; ++d) {
            double center = ((double)d + 0.5) * scale - 0.5;
            double sum = 0.0;
            int isum = 0;
            int nearest_tap = 0;
            double nearest_dist = 1.0e30;
            for (int j = 0; j < axis->count[d]; ++j) {
                int sx = axis->start[d] + j;
                double distance = ((double)sx - center) / scale;
                double weight = image_lanczos3(distance);
                axis->weights[offset + (size_t)j] = 0;
                sum += weight;
                if (fabs((double)sx - center) < nearest_dist) {
                    nearest_dist = fabs((double)sx - center);
                    nearest_tap = j;
                }
            }
            if (fabs(sum) < 1.0e-12) {
                axis->weights[offset + (size_t)nearest_tap] = IMAGE_FILTER_ONE;
                isum = IMAGE_FILTER_ONE;
            } else {
                for (int j = 0; j < axis->count[d]; ++j) {
                    int sx = axis->start[d] + j;
                    double distance = ((double)sx - center) / scale;
                    double weight = image_lanczos3(distance) / sum;
                    long q = lround(weight * (double)IMAGE_FILTER_ONE);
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
    return 1;
fail:
    image_axis_dispose(axis);
    return 0;
}

static void image_sink_dispose(ImageSink *sink);

static void image_sink_flush_row(ImageSink *sink, int slot) {
    int row = sink->row_id[slot];
    if (row < 0) return;
    int32_t *accum = sink->vertical + (size_t)slot * (size_t)sink->output_w * 4U;
    uint32_t *out = sink->pixels + (size_t)row * (size_t)sink->output_w;
    for (int x = 0; x < sink->output_w; ++x) {
        int64_t q[4];
        unsigned int a, r, g, b;
        for (int c = 0; c < 4; ++c) {
            int64_t v = accum[(size_t)x * 4U + (size_t)c];
            q[c] = v >= 0 ? (v + IMAGE_FILTER_ONE / 2) / IMAGE_FILTER_ONE
                          : (v - IMAGE_FILTER_ONE / 2) / IMAGE_FILTER_ONE;
            if (q[c] < 0) q[c] = 0;
            if (q[c] > 65280) q[c] = 65280;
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
    memset(accum, 0, (size_t)sink->output_w * 4U * sizeof(int32_t));
    sink->row_id[slot] = -1;
}

static void image_sink_process_row(ImageSink *sink, int sy) {
    size_t base = 0;
    /* Horizontal pass: premultiply alpha, apply widened Lanczos-3, and keep
     * Q8 precision for the vertical pass. */
    for (int dx = 0; dx < sink->output_w; ++dx) {
        int start = sink->x_axis.start[dx];
        int count = sink->x_axis.count[dx];
        int64_t sums[4] = {0, 0, 0, 0};
        for (int j = 0; j < count; ++j) {
            uint32_t p = sink->source_row[start + j];
            unsigned int r = p & 255U;
            unsigned int g = (p >> 8) & 255U;
            unsigned int b = (p >> 16) & 255U;
            unsigned int a = (p >> 24) & 255U;
            int weight = sink->x_axis.weights[base + (size_t)j];
            sums[0] += (int64_t)((r * a + 127U) / 255U) * weight;
            sums[1] += (int64_t)((g * a + 127U) / 255U) * weight;
            sums[2] += (int64_t)((b * a + 127U) / 255U) * weight;
            sums[3] += (int64_t)a * weight;
        }
        for (int c = 0; c < 4; ++c) {
            int64_t q = sums[c] >= 0 ? (sums[c] + 32) / 64 : (sums[c] - 32) / 64;
            if (q < 0) q = 0;
            if (q > 65280) q = 65280;
            sink->horizontal[(size_t)dx * 4U + (size_t)c] = (uint16_t)q;
        }
        base += (size_t)count;
    }

    /* Vertical pass streams source rows into an eight-row ring. Lanczos-3's
     * support spans at most seven destination rows, so no full intermediate
     * image is needed. Completed rows are emitted as soon as their final tap
     * has arrived. */
    base = 0;
    for (int dy = 0; dy < sink->output_h; ++dy) {
        int first = sink->y_axis.start[dy];
        int count = sink->y_axis.count[dy];
        if (sy >= first && sy < first + count) {
            int slot = dy % IMAGE_FILTER_RING;
            if (sink->row_id[slot] != dy) {
                if (sink->row_id[slot] >= 0) image_sink_flush_row(sink, slot);
                memset(sink->vertical + (size_t)slot * (size_t)sink->output_w * 4U,
                       0, (size_t)sink->output_w * 4U * sizeof(int32_t));
                sink->row_id[slot] = dy;
            }
            {
                int weight = sink->y_axis.weights[base + (size_t)(sy - first)];
                int32_t *accum = sink->vertical + (size_t)slot * (size_t)sink->output_w * 4U;
                for (int x = 0; x < sink->output_w * 4; ++x)
                    accum[x] += (int32_t)sink->horizontal[x] * weight;
            }
            if (sy == first + count - 1) image_sink_flush_row(sink, slot);
        }
        base += (size_t)count;
    }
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
    /* Decode at up to roughly 4x the requested size before area filtering.
     * Avoids enlarging libjpeg's coarse 1/8 IDCT thumbnail. */
    while (c->scale_denom < 8) {
        int next_denom = (int)c->scale_denom * 2;
        unsigned int next_w = c->image_width / (unsigned int)next_denom;
        unsigned int next_h = c->image_height / (unsigned int)next_denom;
        int too_large = (unsigned long long)next_w * next_h > IMAGE_MAX_PIXELS;
        int too_detailed = max_w > 0 && max_h > 0 &&
                           (next_w > (unsigned int)(max_w * 4) ||
                            next_h > (unsigned int)(max_h * 4));
        c->scale_denom = next_denom;
        if (!too_large && !too_detailed) break;
    }
    jpeg_start_decompress(c);
    if (c->output_width == 0 || c->output_height == 0 ||
        (unsigned long long)c->output_width * c->output_height > IMAGE_MAX_PIXELS) {
        image_set_error("JPEG dimensions exceed decode limit");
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
    png_read_info(png, info);
    png_get_IHDR(png, info, &w, &h, &depth, &type, &interlace, NULL, NULL);
    if (interlace != PNG_INTERLACE_NONE) {
        image_set_error("PNG interlaced image is unsupported");
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        return 0;
    }
    if (w == 0 || h == 0 || (unsigned long long)w * h > 16000000ULL) {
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
    rowbytes = png_get_rowbytes(png, info);
    if (rowbytes < (png_size_t)w * 4U) {
        image_set_error("PNG RGBA row is shorter than expected");
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        return 0;
    }
    if (!image_sink_init(sink, (int)w, (int)h, max_w, max_h)) {
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        return 0;
    }
    row = (png_bytep)malloc(rowbytes);
    if (!row) {
        image_set_error("PNG row allocation failed");
        image_sink_dispose(sink);
        png_destroy_read_struct(&png, &info, NULL);
        free(sink);
        return 0;
    }
    for (png_uint_32 sy = 0; sy < h; ++sy) {
        png_read_row(png, (png_bytep)row, NULL);
        for (png_uint_32 sx = 0; sx < w; ++sx) {
            unsigned char *q = (unsigned char *)row + (size_t)sx * 4U;
            image_sink_put(sink, (int)sx, (int)sy, q[0], q[1], q[2], q[3]);
        }
    }
    free((void *)row);
    row = NULL;
    png_read_end(png, NULL);
    png_destroy_read_struct(&png, &info, NULL);
    image_sink_finish(sink, pixels, outw, outh);
    free(sink);
    g_image_error[0] = 0;
    return 1;
}

static void image_webp_rgba_to_native_inplace(unsigned char *rgba, size_t count) {
    uint32_t *out = (uint32_t *)rgba;
    for (size_t i = 0; i < count; ++i) {
        unsigned char *q = rgba + i * 4U;
        unsigned int r = q[0], g = q[1], b = q[2], a = q[3];
        out[i] = image_pack_pixel(r, g, b, a);
    }
}

static int load_webp_mem(const unsigned char *data, size_t len,
                         uint32_t **pixels, int *outw, int *outh,
                         int max_w, int max_h) {
    int w = 0, h = 0, lossless = 0, alpha = 0;
    unsigned char *rgba;
    ImageSink *sink;
    if (len < 16 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WEBP", 4) != 0) return 0;
    if (!twp_get_info_from_memory((void *)data, (int)len, &w, &h, &lossless, &alpha)) {
        image_set_error("WebP header/info parse failed");
        return 0;
    }
    if (lossless) {
        image_set_error("WebP is lossless and this decoder path rejects lossless input");
        return 0;
    }
    if (w <= 0 || h <= 0 || (unsigned long long)w * h > IMAGE_MAX_PIXELS) {
        image_set_error("WebP dimensions rejected: %dx%d", w, h);
        return 0;
    }
    rgba = twp_read_from_memory((void *)data, (int)len, &w, &h, twp_FORMAT_RGBA, 0);
    if (!rgba) {
        image_set_error("WebP pixel decode failed");
        return 0;
    }

    /* A full-size WebP already arrives as one RGBA allocation from tiny_webp.
     * Do not allocate a second, equally large ImageSink output buffer just to
     * copy it. Convert RGBA bytes in place to the app's AABBGGRR pixel words.
     * This is especially important on PSP: a 1280x1829 page otherwise needs
     * about 17.9 MiB for two simultaneous 32-bit image buffers. */
    {
        int target_w, target_h;
        image_target_size(w, h, max_w, max_h, &target_w, &target_h);
        if (target_w == w && target_h == h) {
            uint32_t *out = (uint32_t *)rgba;
            image_webp_rgba_to_native_inplace(rgba, (size_t)w * (size_t)h);
            if (pixels) *pixels = out;
            else free(out);
            if (outw) *outw = w;
            if (outh) *outh = h;
            g_image_error[0] = 0;
            return 1;
        }
    }

    sink = (ImageSink *)calloc(1, sizeof(ImageSink));
    if (!sink) {
        free(rgba);
        image_set_error("WebP downscale state allocation failed");
        return 0;
    }
    if (!image_sink_init(sink, w, h, max_w, max_h)) {
        free(rgba);
        free(sink);
        return 0;
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            unsigned char *q = rgba + ((size_t)y * (size_t)w + (size_t)x) * 4U;
            image_sink_put(sink, x, y, q[0], q[1], q[2], q[3]);
        }
    }
    free(rgba);
    image_sink_finish(sink, pixels, outw, outh);
    free(sink);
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
    if (len >= 2 && data[0] == 0xFF && data[1] == 0xD8) {
        image_set_error("JPEG decoder failed");
        return load_jpeg_mem(data, len, pixels, w, h, max_w, max_h);
    }
    if (len >= 8 && !png_sig_cmp(data, 0, 8)) {
        image_set_error("PNG decoder failed");
        return load_png_mem(data, len, pixels, w, h, max_w, max_h);
    }
    if (len >= 16 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) {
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

int image_load_memory(const unsigned char *data, size_t len,
                      uint32_t **pixels, int *w, int *h,
                      int max_w, int max_h) {
    unsigned int t0 = nh_ms();
    int ok;
    nh_diag("DECODE start type=%s bytes=%lu max=%dx%d",
            image_detect_type(data, len), (unsigned long)len, max_w, max_h);
    memprof_mark("image-decode-enter");
    ok = image_load_memory_impl(data, len, pixels, w, h, max_w, max_h);
    if (ok) {
        nh_diag("DECODE ok in %ums -> %dx%d (%lu KB of pixels)", nh_ms() - t0,
                w ? *w : 0, h ? *h : 0,
                (unsigned long)((w && h) ? ((size_t)*w * (size_t)*h * 4 / 1024) : 0));
    } else {
        nh_diag("DECODE FAILED in %ums: %s", nh_ms() - t0, image_last_error());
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
