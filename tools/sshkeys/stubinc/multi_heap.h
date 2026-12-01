#pragma once
#include <stddef.h>
typedef struct t_mh *multi_heap_handle_t;
multi_heap_handle_t multi_heap_register(void *start, size_t size);
void *multi_heap_malloc(multi_heap_handle_t h, size_t n);
void multi_heap_free(multi_heap_handle_t h, void *p);
size_t multi_heap_free_size(multi_heap_handle_t h);
size_t multi_heap_get_allocated_size(multi_heap_handle_t h, void *p);
/* (0.76.0-rc9) the arena's numbers in 'ssh' */
typedef struct { size_t total_free_bytes, total_allocated_bytes, largest_free_block,
                 minimum_free_bytes, allocated_blocks, free_blocks, total_blocks; } multi_heap_info_t;
void multi_heap_get_info(multi_heap_handle_t h, multi_heap_info_t *info);
