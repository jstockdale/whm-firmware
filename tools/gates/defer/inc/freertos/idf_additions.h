#pragma once
#include "freertos/FreeRTOS.h"
BaseType_t xTaskCreateWithCaps(TaskFunction_t f, const char *n, uint32_t st,
                               void *a, int pr, TaskHandle_t *h, uint32_t caps);
