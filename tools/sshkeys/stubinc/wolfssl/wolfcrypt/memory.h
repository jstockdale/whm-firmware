#pragma once
#include <stddef.h>
typedef unsigned char byte;
typedef unsigned int word32;
typedef void *(*wolfSSL_Malloc_cb)(size_t);
typedef void (*wolfSSL_Free_cb)(void *);
typedef void *(*wolfSSL_Realloc_cb)(void *, size_t);
int wolfSSL_SetAllocators(wolfSSL_Malloc_cb m, wolfSSL_Free_cb f, wolfSSL_Realloc_cb r);
int wolfSSL_GetAllocators(wolfSSL_Malloc_cb *m, wolfSSL_Free_cb *f, wolfSSL_Realloc_cb *r);
