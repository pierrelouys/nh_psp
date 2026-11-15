#include "me_host.h"
#include <stdlib.h>
#include <string.h>

#if defined(NH_USE_ME) || defined(NH_ME_SIMULATE)

#ifdef NH_USE_ME
#include "app.h"
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <me-core-mapper/me-core.h>   /* defines the ME entry code: include exactly once */
#define PLAT_UC(p) ((volatile void *)(0x40000000u | (uintptr_t)(p)))
#define PLAT_WB(p, n) sceKernelDcacheWritebackRange((void *)(p), (unsigned)(n))
#define PLAT_WBINV(p, n) sceKernelDcacheWritebackInvalidateRange((void *)(p), (unsigned)(n))
#define PLAT_INV(p, n) sceKernelDcacheInvalidateRange((void *)(p), (unsigned)(n))
#define PLAT_SYNC() asm volatile("sync" ::: "memory")
#define PLAT_DELAY_US(us) sceKernelDelayThread(us)
#define PLAT_NOW_MS() ((unsigned int)(sceKernelGetSystemTimeLow() / 1000u))
#else
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#define nh_diag(...) do { if (getenv("DIAG")) { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define PLAT_UC(p) ((volatile void *)(p))
#define PLAT_WB(p, n) ((void)(p), (void)(n))
#define PLAT_WBINV(p, n) ((void)(p), (void)(n))
#define PLAT_INV(p, n) ((void)(p), (void)(n))
#define PLAT_SYNC() __sync_synchronize()
#define PLAT_DELAY_US(us) usleep(us)
static unsigned int plat_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned int)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}
#define PLAT_NOW_MS() plat_now_ms()
#endif

#define ME_MAGIC 0xC0DEC0DEu

/* Everything the two cores share lives here and is only ever touched through
 * the uncached alias, so no cache maintenance is needed for the mailbox. */
typedef struct {
    volatile uint32_t magic;   /* written by the ME when its worker is running */
    volatile uint32_t cmd;     /* host: 1 = run job; ME: back to 0 when finished */
    volatile uint32_t done;    /* ME: incremented after every finished job */
    volatile uint32_t pad[13];
    MeJobDesc job;
} __attribute__((aligned(64))) MeMbox;

static MeMbox g_mbox_store;
static volatile MeMbox *g_mbox;      /* uncached alias; read once by the ME at start */

/* ----------------------------------------------------------------- ME side */

#ifdef NH_USE_ME
__attribute__((noinline, aligned(4)))
void meLibOnProcess(void) {
    volatile MeMbox *mb;
    meLibDcacheWritebackInvalidateAll();
    mb = g_mbox;
    mb->magic = ME_MAGIC;
    meLibSync();
    for (;;) {
        if (mb->cmd == 1) {
            meLibDcacheWritebackInvalidateAll();     /* drop anything stale, input/tables come from RAM */
            mecodec_run((MeJobDesc *)&mb->job);
            meLibDcacheWritebackInvalidateAll();     /* push arena + pixels to RAM */
            mb->done = mb->done + 1;
            meLibSync();
            mb->cmd = 0;
            meLibSync();
        }
        meLibDelayPipeline();
    }
}
#else
static void *sim_worker(void *arg) {
    (void)arg;
    g_mbox->magic = ME_MAGIC;
    for (;;) {
        if (g_mbox->cmd == 1) {
            const char *slow = getenv("ME_SIM_DELAY_MS");
            if (slow) usleep((useconds_t)atoi(slow) * 1000u);
            if (getenv("ME_SIM_HANG")) { for (;;) usleep(100000); }
            mecodec_run((MeJobDesc *)&g_mbox->job);
            PLAT_SYNC();
            g_mbox->done = g_mbox->done + 1;
            PLAT_SYNC();
            g_mbox->cmd = 0;
        }
        usleep(200);
    }
    return NULL;
}
#endif

/* --------------------------------------------------------------- host side */

struct MeTicket {
    void *out_raw;        /* malloc'd block holding the pixel buffer */
    size_t out_off;       /* aligned start inside out_raw */
    size_t out_bytes;
    void *arena_raw;
    uint32_t seq;
    unsigned int t0, timeout_ms;
};

static int g_state;                  /* 0 untried, 1 running, -1 unavailable */
static int g_dead;
static MeTicket *g_inflight;
static unsigned int g_last_ms;
static uint32_t g_seq;

int me_start(void) {
    unsigned int t0;
    if (g_state) return g_state > 0;
    g_state = -1;
    mecodec_prepare();
    PLAT_WBINV(&g_mbox_store, sizeof(g_mbox_store));
    g_mbox = (volatile MeMbox *)PLAT_UC(&g_mbox_store);
    memset((void *)g_mbox, 0, sizeof(g_mbox_store));
#ifdef NH_USE_ME
    nh_diag("ME: init begin (extract kcall.prx, load it into the kernel partition, reset the ME)");
    {
        int rc = meLibDefaultInit();
        nh_diag("ME: meLibDefaultInit returned %d", rc);
        if (rc < 0) {
            nh_diag("ME: custom core init failed rc=%d (needs custom firmware; kcall.prx must be writable next to the EBOOT)", rc);
            return 0;
        }
        if (rc != ME_CORE_T2_IMG_TABLE && rc != ME_CORE_IMG_TABLE) {
            nh_diag("ME: unsupported ME image table %d", rc);
            return 0;
        }
    }
#else
    {
        pthread_t th;
        if (pthread_create(&th, NULL, sim_worker, NULL) != 0) return 0;
        pthread_detach(th);
    }
#endif
    t0 = PLAT_NOW_MS();
    while (g_mbox->magic != ME_MAGIC) {
        if (PLAT_NOW_MS() - t0 > 1500u) {
            nh_diag("ME: worker did not answer, Media Engine decode disabled");
            return 0;
        }
        PLAT_DELAY_US(1000);
    }
    g_state = 1;
    nh_diag("ME: worker running (arena jobs, WebP + JPEG)");
    return 1;
}

int me_active(void) { return g_state > 0 && !g_dead; }
int me_busy(void) { return g_inflight != NULL; }
void me_shutdown(void) { /* the ME keeps polling; nothing to release */ }
unsigned int me_last_job_ms(void) { return g_last_ms; }

/* 64-byte aligned block with a spare cache line on both sides, so a line the
 * ME writes back can never overlap a neighbouring heap header or object. */
static void *guarded_alloc(size_t size, void **raw_out, size_t *off_out) {
    size_t rounded = (size + 63u) & ~(size_t)63u;
    uint8_t *raw = (uint8_t *)malloc(rounded + 256u);
    uintptr_t start;
    if (!raw) return NULL;
    start = (((uintptr_t)raw + 63u) & ~(uintptr_t)63u) + 64u;
    *raw_out = raw;
    *off_out = (size_t)(start - (uintptr_t)raw);
    return (void *)start;
}

MeTicket *me_job_begin(const MeProbe *probe, const unsigned char *data, size_t len,
                       int tw, int th, int opt) {
    MeTicket *t;
    size_t arena_bytes, out_bytes;
    void *arena, *out;
    size_t arena_off, out_off;
    volatile MeJobDesc *j;

    if (!me_active() || g_inflight || !probe || tw <= 0 || th <= 0) return NULL;
    arena_bytes = mecodec_arena_bytes(probe, tw, th, opt);
    out_bytes = (size_t)tw * (size_t)th * 4u;
    t = (MeTicket *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    out = guarded_alloc(out_bytes, &t->out_raw, &out_off);
    arena = out ? guarded_alloc(arena_bytes, &t->arena_raw, &arena_off) : NULL;
    if (!out || !arena) {
        free(t->out_raw);
        free(t->arena_raw);
        free(t);
        return NULL;
    }
    t->out_off = out_off;
    t->out_bytes = out_bytes;

    /* Cache protocol: nothing of ours may be dirty in the main CPU cache for
     * ranges the ME reads or writes, and stale lines must not survive for the
     * ranges the ME writes. */
    PLAT_WB(data, len);
    PLAT_WBINV(arena, arena_bytes);
    PLAT_WBINV(out, out_bytes);

    j = &g_mbox->job;
    j->kind = (uint32_t)probe->kind;
    j->in = (uintptr_t)data;
    j->in_len = (uint32_t)len;
    j->w = (uint32_t)probe->w;
    j->h = (uint32_t)probe->h;
    j->tw = (uint32_t)tw;
    j->th = (uint32_t)th;
    j->opt = (uint32_t)opt;
    j->arena = (uintptr_t)arena;
    j->arena_size = (uint32_t)arena_bytes;
    j->out = (uintptr_t)out;
    j->ok = 0;
    j->err = 0;
    t->seq = ++g_seq;
    t->t0 = PLAT_NOW_MS();
    {
        /* generous: the ME is not known to be faster than the CPU */
        unsigned long long mpx = ((unsigned long long)probe->w * (unsigned long long)probe->h) / 1000000ull;
        t->timeout_ms = 12000u + (unsigned int)(mpx * 6000ull);
    }
#ifdef NH_ME_SIMULATE
    if (getenv("ME_SIM_TIMEOUT_MS")) t->timeout_ms = (unsigned int)atoi(getenv("ME_SIM_TIMEOUT_MS"));
#endif
    PLAT_SYNC();
    g_mbox->cmd = 1;
    PLAT_SYNC();
    g_inflight = t;
    return t;
}

int me_job_poll(MeTicket *t, uint32_t **pixels, const char **err) {
    unsigned int now;
    volatile MeJobDesc *j;
    if (!t || t != g_inflight) { if (err) *err = "ME: bad ticket"; return -1; }
    now = PLAT_NOW_MS();
    if (g_mbox->done != t->seq) {
        if (now - t->t0 > t->timeout_ms) {
            /* The ME may still be writing: never reuse or free its buffers. */
            g_dead = 1;
            g_inflight = NULL;
            g_last_ms = now - t->t0;
            nh_diag("ME: job timed out after %ums, Media Engine decode disabled for this session", g_last_ms);
            if (err) *err = "Media Engine decode timed out";
            free(t);
            return -1;
        }
        return 0;
    }
    j = &g_mbox->job;
    g_last_ms = now - t->t0;
    g_inflight = NULL;
    free(t->arena_raw);
    if (!j->ok) {
        if (err) *err = j->err ? (const char *)j->err : "Media Engine decode failed";
        free(t->out_raw);
        free(t);
        return -1;
    }
    PLAT_INV((uint8_t *)t->out_raw + t->out_off, t->out_bytes);
    /* move the pixels down to the start of the malloc block so the caller can free() it */
    memmove(t->out_raw, (uint8_t *)t->out_raw + t->out_off, t->out_bytes);
    if (pixels) *pixels = (uint32_t *)t->out_raw; else free(t->out_raw);
    free(t);
    if (err) *err = NULL;
    return 1;
}

#else  /* ---- stubs: no Media Engine in this build ---- */

int me_start(void) { return 0; }
int me_active(void) { return 0; }
int me_busy(void) { return 0; }
void me_shutdown(void) {}
unsigned int me_last_job_ms(void) { return 0; }
MeTicket *me_job_begin(const MeProbe *probe, const unsigned char *data, size_t len, int tw, int th, int opt) {
    (void)probe; (void)data; (void)len; (void)tw; (void)th; (void)opt;
    return NULL;
}
int me_job_poll(MeTicket *t, uint32_t **pixels, const char **err) {
    (void)t; (void)pixels;
    if (err) *err = "ME unavailable";
    return -1;
}

#endif
