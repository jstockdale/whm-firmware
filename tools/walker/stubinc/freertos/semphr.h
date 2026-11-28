/* walker harness: the semaphore surface main/ui.c uses (0.74.2-rc4: the
 * display task's nap - a binary semaphore its wake alarm gives from the
 * alarm's interrupt; see stubs.c) */
#pragma once
#include "FreeRTOS.h"
typedef void *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateBinary(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t);
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken);
