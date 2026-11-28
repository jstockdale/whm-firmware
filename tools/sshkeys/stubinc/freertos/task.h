#pragma once
#include "freertos/FreeRTOS.h"
void vTaskDelay(TickType_t t);
BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack,
                                   void *arg, unsigned prio, TaskHandle_t *h, int core);
