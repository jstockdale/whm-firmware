/* host stand-ins for the few FreeRTOS names main/whm_defer.c uses */
#pragma once
#include <stdint.h>
typedef void *TaskHandle_t;
typedef int BaseType_t;
typedef uint32_t TickType_t;
typedef void (*TaskFunction_t)(void *);
#define pdPASS 1
#define pdTRUE 1
#define tskNO_AFFINITY 0x7FFFFFFF
#define pdMS_TO_TICKS(ms) ((TickType_t)((uint64_t)(ms) * 100 / 1000))
