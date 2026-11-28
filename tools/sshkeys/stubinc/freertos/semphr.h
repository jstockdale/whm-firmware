#pragma once
#include "freertos/FreeRTOS.h"
/* a mutex is a pthread mutex, so ThreadSanitizer sees the lock */
typedef struct t_sem *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
void vSemaphoreDelete(SemaphoreHandle_t s);
