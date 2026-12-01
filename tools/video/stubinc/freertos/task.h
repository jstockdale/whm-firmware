#pragma once
#include "FreeRTOS.h"
typedef void *TaskHandle_t;
#define tskNO_AFFINITY ((BaseType_t)0x7FFFFFFF)   /* (rc6) the transport bench's helper */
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
/* (rc7) the sender task's doorbell; in FreeRTOS these are macros over the
   generic notify calls, here plain functions */
BaseType_t xTaskNotifyGive(TaskHandle_t t);
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait);
