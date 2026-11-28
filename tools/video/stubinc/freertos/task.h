#pragma once
#include "FreeRTOS.h"
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
void vTaskDelay(TickType_t t);
void vTaskDelete(TaskHandle_t t);
TickType_t xTaskGetTickCount(void);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
BaseType_t xTaskCreate(TaskFunction_t f, const char *n, uint32_t st, void *a,
                       UBaseType_t pr, TaskHandle_t *h);
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t f, const char *n, uint32_t st,
                                   void *a, UBaseType_t pr, TaskHandle_t *h, BaseType_t core);
BaseType_t xTaskCreateWithCaps(TaskFunction_t f, const char *n, uint32_t st, void *a,
                               UBaseType_t pr, TaskHandle_t *h, uint32_t caps);
BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t f, const char *n, uint32_t st,
                               void *a, UBaseType_t pr, TaskHandle_t *h, BaseType_t core, uint32_t caps);
void vTaskDeleteWithCaps(TaskHandle_t t);
