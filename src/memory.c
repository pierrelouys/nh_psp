/* Heap availability monitor (user mode, no probe thread, no allocation while sampling).
 *
 * The heap is one block taken from the user partition at startup and handed to newlib malloc through
 * sbrk(). Free memory is therefore known without allocating anything:
 *
 *   total_available = mallinfo().fordblks        free bytes inside the arena
 *                   + (heap_end - sbrk(0))       heap block not yet given to malloc
 *   top_block       = mallinfo().keepcost        free chunk at the top of the arena
 *                   + (heap_end - sbrk(0))       = the largest block malloc can still carve without a free hole
 *
 * heap_end is not exported by the SDK, so nh_memory_start() measures it once, at startup before any
 * worker runs: malloc is asked for 256 KB, 64 KB, 16 KB and 4 KB blocks until it refuses, sbrk(0) is read
 * and everything is freed again (a few milliseconds). After that a sample is only mallinfo() plus sbrk(0).
 *
 * The calibration calls __real_malloc/__real_free, so it bypasses the allocation profiler (src/memprof.c)
 * and does not show up in its counters.
 *
 * Limit: mallinfo() does not report the largest free hole inside the arena, so top_block is a lower bound
 * of the largest allocatable block. Memory outside the heap block (system reserve, sceNet pool) is not
 * counted. The old probe measured the true figure by exhausting the heap; it allocated about 0.5 GB of
 * blocks per sample and blocked the UI thread each time.
 */
/* The build uses -std=c99, which hides sbrk() in newlib's <unistd.h>; these make the SDK header declare it. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "app.h"
#include "memory.h"
#include <malloc.h>
#include <stdlib.h>
#include <unistd.h>
#include <pspkernel.h>

extern void *__real_malloc(size_t size);
extern void __real_free(void *ptr);

static uintptr_t g_heap_end;
static int g_ready;

int nh_memory_start(void) {
    static const size_t steps[] = { 256U * 1024U, 64U * 1024U, 16U * 1024U, 4U * 1024U };
    void *head = NULL, *brk;
    size_t i;
    unsigned int t0 = sceKernelGetSystemTimeLow(), us;
    g_ready = 0;
    /* Blocks are chained through their own first word: nothing is allocated to track them. */
    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        void *block;
        while ((block = __real_malloc(steps[i])) != NULL) {
            *(void **)block = head;
            head = block;
        }
    }
    brk = sbrk(0);
    while (head) {
        void *next = *(void **)head;
        __real_free(head);
        head = next;
    }
    us = sceKernelGetSystemTimeLow() - t0;
    if (brk == (void *)-1) {
        nh_diag("MEMORY monitor: sbrk(0) failed, heap end unknown (calibration %u us)", us);
        return 0;
    }
    g_heap_end = (uintptr_t)brk;
    g_ready = 1;
    nh_diag("MEMORY monitor: mallinfo sampling, heap_end=0x%08x calibration=%u us", (unsigned int)g_heap_end, us);
    return 1;
}

int nh_memory_sample(NhMemStatus *out) {
    struct mallinfo mi;
    void *brk;
    uint32_t room = 0;
    if (!out || !g_ready) return 0;
    mi = mallinfo();
    brk = sbrk(0);
    if (brk != (void *)-1 && g_heap_end > (uintptr_t)brk) room = (uint32_t)(g_heap_end - (uintptr_t)brk);
    out->total_available = (uint32_t)mi.fordblks + room;
    out->top_block = (uint32_t)mi.keepcost + room;
    out->in_use = (uint32_t)mi.uordblks;
    out->arena = (uint32_t)mi.arena;
    return 1;
}
