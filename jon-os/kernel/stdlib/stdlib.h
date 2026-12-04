#ifndef STDLIB_H
#define STDLIB_H

#include <stdint.h>
#include <stddef.h>
#include "boot_info.h"
#include "mm/heap.h"

void      mem_init(boot_info_t *boot_info);
void     *malloc(size_t size);
void     *calloc(size_t count, size_t size);
void     *realloc(void *ptr, size_t size);
void      free(void *ptr);
void      heap_stats(uint64_t *out_free_bytes, uint64_t *out_free_blocks);
heap_t   *kernel_heap_ptr(void);

/* ---- PRNG (xorshift32) ---- */
void      srand(uint32_t seed);
uint32_t  rand(void);

#endif /* STDLIB_H */
