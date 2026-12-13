#pragma once
#include <stdlib.h>
#include <stdint.h>

#define MALLOC_CAP_8BIT     (1 << 0)
#define MALLOC_CAP_INTERNAL (1 << 1)

static inline void *heap_caps_malloc(size_t n, uint32_t caps)
{
    (void)caps;
    return malloc(n);
}
static inline void heap_caps_free(void *p) { free(p); }
static inline uint32_t heap_caps_get_free_size(uint32_t caps)
{
    (void)caps;
    return 512 * 1024;
}
static inline uint32_t heap_caps_get_largest_free_block(uint32_t caps)
{
    (void)caps;
    return 128 * 1024;
}
