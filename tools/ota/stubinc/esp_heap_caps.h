#pragma once
#include <stdlib.h>
#include <stdint.h>
#define MALLOC_CAP_SPIRAM (1 << 10)
void *heap_caps_malloc(size_t n, uint32_t caps);
