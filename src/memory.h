/* Free-heap monitor: mallinfo() + sbrk(0) sampling, no probe thread and no allocation. See memory.c. */
#ifndef NH_MEMORY_H
#define NH_MEMORY_H
#include <stdint.h>

typedef struct {
    uint32_t total_available;   /* free bytes inside the arena + heap block not yet given to malloc */
    uint32_t top_block;         /* free chunk at the top of the arena + the same untouched room: lower bound of the largest block */
    uint32_t in_use, arena;
} NhMemStatus;

/* Measure where the heap block ends (once, before the app runs). Returns 1 on success. */
int nh_memory_start(void);
/* Take a sample. Returns 0 if nh_memory_start() has not succeeded. Cheap: safe to call from any thread. */
int nh_memory_sample(NhMemStatus *out);

#endif
