/* Bump allocator over a caller-supplied block.
 *
 * Code that may run on the Media Engine cannot call malloc() (the C heap is
 * not safe across the two cores) and must not write to globals (the ME and
 * the main CPU have non-coherent data caches). Such code takes a Bump*; with
 * NULL it falls back to malloc/free so the very same functions serve the CPU.
 */
#ifndef MEBUMP_H
#define MEBUMP_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct {
    uint8_t *p;
    size_t left;
} Bump;

static inline void bump_init(Bump *b, void *mem, size_t size) {
    b->p = (uint8_t *)(((uintptr_t)mem + 15u) & ~(uintptr_t)15u);
    b->left = size - (size_t)(b->p - (uint8_t *)mem);
}
static inline void *bump_alloc(Bump *b, size_t n) {
    void *r;
    n = (n + 15u) & ~(size_t)15u;
    if (!b) return malloc(n);
    if (n > b->left) return NULL;
    r = b->p;
    b->p += n;
    b->left -= n;
    return r;
}
/* free only releases heap memory; arena memory goes away with the arena */
static inline void bump_free(Bump *b, void *p) {
    if (!b) free(p);
}
#endif
