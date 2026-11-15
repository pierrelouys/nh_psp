/* Runs mecodec_run() exactly as the Media Engine worker would: private arena,
 * output buffer from the caller, and malloc() forbidden while the job runs.
 * usage: mecodec_driver in.{webp,jpg} max_w max_h out.raw */
#define _GNU_SOURCE
#include "../src/mecodec.h"
#include "../src/imgscale.h"
#include "../src/jpegfast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_forbid;
void *__real_malloc(size_t); void *__real_calloc(size_t, size_t); void *__real_realloc(void *, size_t);
void *__wrap_malloc(size_t n) { if (g_forbid) { fprintf(stderr, "malloc during ME job!\n"); abort(); } return __real_malloc(n); }
void *__wrap_calloc(size_t a, size_t b) { if (g_forbid) { fprintf(stderr, "calloc during ME job!\n"); abort(); } return __real_calloc(a, b); }
void *__wrap_realloc(void *p, size_t n) { if (g_forbid) { fprintf(stderr, "realloc during ME job!\n"); abort(); } return __real_realloc(p, n); }

static void target(int w, int h, int mw, int mh, int *tw, int *th) {   /* same rounding as image_target_size() */
    long long sw = w, sh = h; *tw = w; *th = h;
    if (mw > 0 && mh > 0 && (w > mw || h > mh)) {
        if (sw * mh >= sh * mw) { *tw = mw; *th = (int)((sh * mw + sw / 2) / sw); }
        else { *th = mh; *tw = (int)((sw * mh + sh / 2) / sh); }
        if (*tw < 1) *tw = 1;
        if (*th < 1) *th = 1;
    }
}
int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *d = malloc(n); if (fread(d, 1, n, f) != (size_t)n) return 2; fclose(f);
    int mw = atoi(argv[2]), mh = atoi(argv[3]);
    MeProbe pr; if (!mecodec_probe(d, n, &pr)) { puts("UNSUPPORTED"); return 3; }
    int tw, th; target(pr.w, pr.h, mw, mh, &tw, &th);
    int opt = 0;
    if (pr.kind == MECODEC_WEBP) opt = (mw > 0 && mw <= 96 && mh <= 96) || (pr.w >= 3 * tw && pr.h >= 3 * th);
    else { opt = jpegf_pick_denom(pr.w, pr.h, tw, th); if (getenv("DENOM")) opt = atoi(getenv("DENOM")); }
    size_t asz = mecodec_arena_bytes(&pr, tw, th, opt);
    void *arena = malloc(asz); uint32_t *out = malloc((size_t)tw * th * 4);
    MeJobDesc j; memset(&j, 0, sizeof(j));
    j.kind = pr.kind; j.in = (uintptr_t)d; j.in_len = n; j.w = pr.w; j.h = pr.h; j.tw = tw; j.th = th; j.opt = opt;
    j.arena = (uintptr_t)arena; j.arena_size = asz; j.out = (uintptr_t)out;
    mecodec_prepare();
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    g_forbid = 1; mecodec_run(&j); g_forbid = 0;
    clock_gettime(CLOCK_MONOTONIC, &b);
    if (!j.ok) { printf("FAIL %s\n", (const char *)j.err); return 1; }
    FILE *o = fopen(argv[4], "wb"); fwrite(out, 4, (size_t)tw * th, o); fclose(o);
    printf("%d %d %.2f arena=%zu opt=%d\n", tw, th, (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6, asz, opt);
    return 0;
}
