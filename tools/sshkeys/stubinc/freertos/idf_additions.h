#pragma once
/* the SSH key store's host test: IDF's idf_additions.h brings in FreeRTOS.h
 * and task.h (xTaskCreatePinnedToCore, pdPASS), and wh_ssh.c uses both
 * before its own #include "freertos/FreeRTOS.h" */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
