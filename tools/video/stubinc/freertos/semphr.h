/* video harness: the semaphore surface the firmware uses - sync.c's http
 * token lock (0.74.2-rc4): one task per unit runs at a time here, so a
 * mutex is always free: take succeeds, give releases; and ui.c's nap
 * (0.74.2-rc4, #7): a binary semaphore its wake alarm gives from the
 * alarm's interrupt - a take that waits for it sleeps the task (stubs.c) */
#pragma once
#include "FreeRTOS.h"
typedef void *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken);
