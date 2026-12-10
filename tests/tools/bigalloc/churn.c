/*
 * Allocation churn for BigallocTest.py. The tracer is compiled into this
 * program, so its malloc/free interpose libc's exactly as the LD_PRELOAD shim
 * does, and dump_once() can be called deterministically.
 *
 * Big allocations are mmap'd (page-aligned plus glibc's chunk header), the
 * pattern that collides in the live table. Each cycle allocates or frees a
 * slot of a fixed pool; every allocation gets a distinct size so the dump
 * can be matched against what is still allocated. Prints the sizes left live.
 */
#include "bigalloc.c"

#include <malloc.h>

#define POOL 64
#define CYCLES 10000

int main(int argc, char **argv)
{
    int keep = argc > 1 ? atoi(argv[1]) : 0;
    mallopt(M_MMAP_THRESHOLD, 128 * 1024); /* pin mmap; no dynamic threshold */
    void *slot[POOL] = { 0 };
    size_t size[POOL] = { 0 };
    uint32_t rng = 12345;
    size_t serial = 0;
    for (int c = 0; c < CYCLES; c++) {
        rng = rng * 1103515245u + 12345u;
        int i = (int)((rng >> 16) % POOL);
        if (slot[i]) {
            free(slot[i]);
            slot[i] = NULL;
        } else {
            serial++;
            size[i] = g_threshold + 4096 * (serial % 256) + serial;
            slot[i] = malloc(size[i]);
            if (!slot[i])
                return 2;
            memset(slot[i], 1, 64);
        }
    }
    int live = 0;
    for (int i = 0; i < POOL; i++) {
        if (!slot[i])
            continue;
        if (live < keep) {
            printf("%zu\n", size[i]);
            live++;
        } else {
            free(slot[i]);
        }
    }
    dump_once();
    return live == keep ? 0 : 3;
}
