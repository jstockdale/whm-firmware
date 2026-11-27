#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM (1 << 10)
#define MALLOC_CAP_8BIT (1 << 2)
#define MALLOC_CAP_INTERNAL (1 << 11)
#define MALLOC_CAP_DMA (1 << 3)
#define MALLOC_CAP_DEFAULT (1 << 12)
void *heap_caps_calloc(size_t n, size_t sz, uint32_t caps);
void *heap_caps_malloc(size_t sz, uint32_t caps);
size_t heap_caps_get_free_size(uint32_t caps);
void heap_caps_free(void *p);
