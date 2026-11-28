#pragma once
#include <stddef.h>
typedef struct t_mh *multi_heap_handle_t;
multi_heap_handle_t multi_heap_register(void *start, size_t size);
void *multi_heap_malloc(multi_heap_handle_t h, size_t n);
void multi_heap_free(multi_heap_handle_t h, void *p);
size_t multi_heap_free_size(multi_heap_handle_t h);
size_t multi_heap_get_allocated_size(multi_heap_handle_t h, void *p);
