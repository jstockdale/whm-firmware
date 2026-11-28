#pragma once
/* a spinlock is a pthread mutex here - not recursive, so a nested critical
   section deadlocks the test, and ThreadSanitizer sees every one */
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
typedef uint32_t TickType_t;
typedef int BaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY 0xffffffffu
typedef struct { pthread_mutex_t m; } portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED { PTHREAD_MUTEX_INITIALIZER }
#define portENTER_CRITICAL(x) pthread_mutex_lock(&(x)->m)
#define portEXIT_CRITICAL(x) pthread_mutex_unlock(&(x)->m)
