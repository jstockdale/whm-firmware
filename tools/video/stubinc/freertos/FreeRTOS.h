/* video harness: host stand-ins for the FreeRTOS surface the firmware uses.
 * Critical sections are REAL checks here: entering one counts, and the
 * scheduler aborts if a task yields (delays, blocks) while holding one -
 * the harness's proof that "outside the lock" code is outside it. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned int UBaseType_t;
#define configTICK_RATE_HZ 100
#define portTICK_PERIOD_MS (1000 / configTICK_RATE_HZ)
#define pdMS_TO_TICKS(ms) ((TickType_t)(((uint64_t)(ms) * configTICK_RATE_HZ) / 1000))
#define portMAX_DELAY 0xffffffffu
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
typedef struct { int owner; int count; } portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED { 0, 0 }
void hv_crit_enter(portMUX_TYPE *m);
void hv_crit_exit(portMUX_TYPE *m);
#define portENTER_CRITICAL(m) hv_crit_enter(m)
#define portEXIT_CRITICAL(m) hv_crit_exit(m)
#define taskENTER_CRITICAL(m) hv_crit_enter(m)
#define taskEXIT_CRITICAL(m) hv_crit_exit(m)
