/* mecodec: one self-contained "decode + resize + colour convert" job.
 *
 * mecodec_run() is the only code that executes on the Media Engine. It reads
 * a job descriptor, a compressed image and a private arena, and writes final
 * 0xAABBGGRR pixels into a caller-provided buffer. It never calls malloc,
 * never touches global state and uses integer maths (plus float inside the
 * Lanczos kernel set-up), so the same function is also used - and tested -
 * on the host and can run on the main CPU.
 */
#ifndef MECODEC_H
#define MECODEC_H
#include <stddef.h>
#include <stdint.h>

#define MECODEC_WEBP 1
#define MECODEC_JPEG 2

typedef struct {
    int kind;          /* MECODEC_* */
    int w, h;          /* source size */
    int ncomp;         /* JPEG: components */
    int hs[3], vs[3];  /* JPEG: sampling factors, so the arena can be sized exactly */
} MeProbe;

typedef struct {
    volatile uint32_t state;      /* see me_host.h; owned by the host glue */
    uint32_t kind;                /* MECODEC_* */
    uintptr_t in;                 /* compressed bytes */
    uint32_t in_len;
    uint32_t w, h;                /* source size (probe) */
    uint32_t tw, th;              /* output size */
    uint32_t opt;                 /* webp: skip loop filter, jpeg: IDCT denominator */
    uintptr_t arena;
    uint32_t arena_size;
    uintptr_t out;                /* tw*th uint32 pixels */
    volatile uint32_t ok;         /* result */
    volatile uintptr_t err;       /* const char* literal on failure */
    volatile uint32_t arena_used; /* diagnostics */
    /* Progress, written by the ME as it goes (the mailbox is uncached, so the host sees it at once).
     * Printed in the FATAL line when a job hangs. 0 = not started, 1 = checks passed / decoding
     * (VP8/JPEG decode incl. loop filter), 2/3/4 = scaling Y/U/V (JPEG: 20+plane), 5 = colour
     * convert, 6 = finished. */
    volatile uint32_t stage;
} MeJobDesc;

/* Cheap header parse on the main CPU. Returns 1 if the ME path can decode it. */
int mecodec_probe(const uint8_t *data, size_t len, MeProbe *probe);
/* Main CPU: shared lookup tables must exist before any ME job starts. */
void mecodec_prepare(void);
/* 1 when every table the ME reads is visible to the caller (on the ME: really in RAM). */
int mecodec_tables_ready(void);
/* Arena bytes the job needs. opt as in MeJobDesc. */
size_t mecodec_arena_bytes(const MeProbe *probe, int tw, int th, int opt);
/* Runs the job; fills d->ok / d->err. */
void mecodec_run(MeJobDesc *d);
#endif
