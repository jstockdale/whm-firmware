/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET (0.74.2-rc11): FreeRTOS, as ESP-IDF 5.5 gives it to the
 * firmware, on host threads (tools/vfleet/rt/vf_rtos.c).
 *
 * Every task is a thread of its own and runs when the host schedules it -
 * both "cores" at once and more; priorities and core pinning are recorded
 * (and shown by 'mem tasks') but do not order anything. A tick is
 * 1000 / CONFIG_FREERTOS_HZ ms (10 ms in this project), on the boot clock:
 * vTaskDelay(1) wakes at the next tick boundary, as on the device; a
 * timeout of n ticks ends at the n-th tick boundary from now. Stacks are
 * counted in bytes (ESP-IDF's FreeRTOS: StackType_t is uint8_t). A
 * critical section is the portMUX's own lock - nothing else stops. What
 * the device asserts on (a mutex given by a task that does not hold it, a
 * mutex taken in an ISR), this asserts on too. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <pthread.h>
#include "sdkconfig.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef uint32_t TickType_t;
typedef uint8_t StackType_t;
typedef void (*TaskFunction_t)(void *);

#define pdFALSE 0
#define pdTRUE 1
#define pdPASS pdTRUE
#define pdFAIL pdFALSE
#define errQUEUE_EMPTY 0
#define errQUEUE_FULL 0
#define errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY (-1)
#define portMAX_DELAY ((TickType_t)0xFFFFFFFFu)
#define configTICK_RATE_HZ CONFIG_FREERTOS_HZ
#define portTICK_PERIOD_MS ((TickType_t)1000 / configTICK_RATE_HZ)
#define portTICK_RATE_MS portTICK_PERIOD_MS
#define pdMS_TO_TICKS(ms) ((TickType_t)(((uint64_t)(ms) * (uint64_t)configTICK_RATE_HZ) / 1000ULL))
#define pdTICKS_TO_MS(t) ((TickType_t)(((uint64_t)(t) * 1000ULL) / (uint64_t)configTICK_RATE_HZ))
#define configMAX_PRIORITIES 25
#define configMAX_TASK_NAME_LEN 16
#define configMINIMAL_STACK_SIZE 768
#define tskIDLE_PRIORITY 0
#define tskNO_AFFINITY ((BaseType_t)0x7FFFFFFF)
#define portNUM_PROCESSORS 2
#define configNUM_CORES 2
#define portSTACK_TYPE uint8_t
#define portBASE_TYPE int
#define portYIELD() vf_task_yield()
#define taskYIELD() vf_task_yield()
#define portYIELD_FROM_ISR(...) do { } while (0)
#define portEND_SWITCHING_ISR(x) do { (void)(x); } while (0)
#define configASSERT(x) do { if (!(x)) vf_assert_failed(__func__, __FILE__, __LINE__, #x); } while (0)
#define portCHAR char
#define portFLOAT float
#define portDOUBLE double
#define portLONG long
#define portSHORT short
#define portBYTE_ALIGNMENT 16
#define pvPortMalloc(n) vf_rtos_malloc(n)
#define vPortFree(p) vf_rtos_free(p)

/* critical sections: the portMUX is a lock of its own */
typedef struct {
    pthread_mutex_t m;
} portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED { PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP }
#define SPINLOCK_INITIALIZER portMUX_INITIALIZER_UNLOCKED
typedef portMUX_TYPE spinlock_t;
void vf_mux_init(portMUX_TYPE *m);
void vf_mux_enter(portMUX_TYPE *m);
void vf_mux_exit(portMUX_TYPE *m);
#define portMUX_INITIALIZE(mux) vf_mux_init(mux)
#define spinlock_initialize(mux) vf_mux_init(mux)
#define portENTER_CRITICAL(mux) vf_mux_enter(mux)
#define portEXIT_CRITICAL(mux) vf_mux_exit(mux)
#define portENTER_CRITICAL_ISR(mux) vf_mux_enter(mux)
#define portEXIT_CRITICAL_ISR(mux) vf_mux_exit(mux)
#define portENTER_CRITICAL_SAFE(mux) vf_mux_enter(mux)
#define portEXIT_CRITICAL_SAFE(mux) vf_mux_exit(mux)
#define taskENTER_CRITICAL(mux) vf_mux_enter(mux)
#define taskEXIT_CRITICAL(mux) vf_mux_exit(mux)
#define taskENTER_CRITICAL_ISR(mux) vf_mux_enter(mux)
#define taskEXIT_CRITICAL_ISR(mux) vf_mux_exit(mux)
#define vPortEnterCritical(mux) vf_mux_enter(mux)
#define vPortExitCritical(mux) vf_mux_exit(mux)
#define taskDISABLE_INTERRUPTS() do { } while (0)
#define taskENABLE_INTERRUPTS() do { } while (0)
#define portDISABLE_INTERRUPTS() do { } while (0)
#define portENABLE_INTERRUPTS() do { } while (0)
#define xPortInIsrContext() vf_in_isr()
#define xPortGetCoreID() vf_core_id()
#define esp_cpu_get_core_id() vf_core_id()

/* tasks */
struct vf_task;
typedef struct vf_task *TaskHandle_t;
typedef TaskHandle_t xTaskHandle;
typedef struct { uint8_t opaque[64]; } StaticTask_t;
typedef enum { eRunning = 0, eReady, eBlocked, eSuspended, eDeleted, eInvalid } eTaskState;
typedef enum { eNoAction = 0, eSetBits, eIncrement, eSetValueWithOverwrite,
               eSetValueWithoutOverwrite } eNotifyAction;
typedef struct xTASK_STATUS {
    TaskHandle_t xHandle;
    const char *pcTaskName;
    UBaseType_t xTaskNumber;
    eTaskState eCurrentState;
    UBaseType_t uxCurrentPriority;
    UBaseType_t uxBasePriority;
    uint32_t ulRunTimeCounter;
    StackType_t *pxStackBase;
    uint32_t usStackHighWaterMark;
    BaseType_t xCoreID;
} TaskStatus_t;

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
                                   void *arg, UBaseType_t prio, TaskHandle_t *out,
                                   BaseType_t core);
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                       UBaseType_t prio, TaskHandle_t *out);
TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
                                           void *arg, UBaseType_t prio, StackType_t *stackbuf,
                                           StaticTask_t *tcb, BaseType_t core);
TaskHandle_t xTaskCreateStatic(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                               UBaseType_t prio, StackType_t *stackbuf, StaticTask_t *tcb);
void vTaskDelete(TaskHandle_t t);
void vTaskDelay(TickType_t ticks);
BaseType_t xTaskDelayUntil(TickType_t *prev, TickType_t inc);
#define vTaskDelayUntil(prev, inc) ((void)xTaskDelayUntil((prev), (inc)))
TickType_t xTaskGetTickCount(void);
TickType_t xTaskGetTickCountFromISR(void);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
TaskHandle_t xTaskGetCurrentTaskHandleForCore(BaseType_t core);
TaskHandle_t xTaskGetIdleTaskHandleForCore(BaseType_t core);
TaskHandle_t xTaskGetHandle(const char *name);
char *pcTaskGetName(TaskHandle_t t);
#define pcTaskGetTaskName(t) pcTaskGetName(t)
UBaseType_t uxTaskGetNumberOfTasks(void);
UBaseType_t uxTaskGetSystemState(TaskStatus_t *out, UBaseType_t n, uint32_t *total_runtime);
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t t);
UBaseType_t uxTaskPriorityGet(TaskHandle_t t);
void vTaskPrioritySet(TaskHandle_t t, UBaseType_t prio);
BaseType_t xTaskGetCoreID(TaskHandle_t t);
#define xTaskGetAffinity(t) xTaskGetCoreID(t)
eTaskState eTaskGetState(TaskHandle_t t);
void vTaskSuspendAll(void);
BaseType_t xTaskResumeAll(void);
BaseType_t xTaskGetSchedulerState(void);
#define taskSCHEDULER_SUSPENDED 0
#define taskSCHEDULER_NOT_STARTED 1
#define taskSCHEDULER_RUNNING 2
void vTaskSetThreadLocalStoragePointer(TaskHandle_t t, BaseType_t i, void *v);
void *pvTaskGetThreadLocalStoragePointer(TaskHandle_t t, BaseType_t i);

/* notifications (index 0, as the firmware uses them) */
BaseType_t xTaskGenericNotify(TaskHandle_t t, UBaseType_t idx, uint32_t v, eNotifyAction a,
                              uint32_t *prev);
#define xTaskNotify(t, v, a) xTaskGenericNotify((t), 0, (v), (a), NULL)
#define xTaskNotifyIndexed(t, i, v, a) xTaskGenericNotify((t), (i), (v), (a), NULL)
#define xTaskNotifyAndQuery(t, v, a, p) xTaskGenericNotify((t), 0, (v), (a), (p))
#define xTaskNotifyGive(t) xTaskGenericNotify((t), 0, 0, eIncrement, NULL)
#define xTaskNotifyFromISR(t, v, a, w) ((w) ? (*(w) = pdFALSE) : 0, xTaskGenericNotify((t), 0, (v), (a), NULL))
#define vTaskNotifyGiveFromISR(t, w) do { if (w) *(w) = pdFALSE; xTaskGenericNotify((t), 0, 0, eIncrement, NULL); } while (0)
uint32_t ulTaskGenericNotifyTake(UBaseType_t idx, BaseType_t clear, TickType_t ticks);
#define ulTaskNotifyTake(c, t) ulTaskGenericNotifyTake(0, (c), (t))
BaseType_t xTaskGenericNotifyWait(UBaseType_t idx, uint32_t clr_entry, uint32_t clr_exit,
                                  uint32_t *val, TickType_t ticks);
#define xTaskNotifyWait(a, b, v, t) xTaskGenericNotifyWait(0, (a), (b), (v), (t))
BaseType_t xTaskGenericNotifyStateClear(TaskHandle_t t, UBaseType_t idx);
#define xTaskNotifyStateClear(t) xTaskGenericNotifyStateClear((t), 0)

/* queues and semaphores (one object, as in FreeRTOS) */
struct vf_queue;
typedef struct vf_queue *QueueHandle_t;
typedef QueueHandle_t SemaphoreHandle_t;
typedef QueueHandle_t xQueueHandle;
typedef QueueHandle_t xSemaphoreHandle;
typedef struct { uint8_t opaque[256]; } __attribute__((aligned(8))) StaticQueue_t;
typedef StaticQueue_t StaticSemaphore_t;
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item);
QueueHandle_t xQueueCreateStatic(UBaseType_t len, UBaseType_t item, uint8_t *buf, StaticQueue_t *q);
void vQueueDelete(QueueHandle_t q);
BaseType_t xQueueGenericSend(QueueHandle_t q, const void *item, TickType_t ticks, BaseType_t pos);
#define queueSEND_TO_BACK 0
#define queueSEND_TO_FRONT 1
#define queueOVERWRITE 2
#define xQueueSend(q, i, t) xQueueGenericSend((q), (i), (t), queueSEND_TO_BACK)
#define xQueueSendToBack(q, i, t) xQueueGenericSend((q), (i), (t), queueSEND_TO_BACK)
#define xQueueSendToFront(q, i, t) xQueueGenericSend((q), (i), (t), queueSEND_TO_FRONT)
#define xQueueOverwrite(q, i) xQueueGenericSend((q), (i), 0, queueOVERWRITE)
#define xQueueSendFromISR(q, i, w) ((w) ? (*(w) = pdFALSE) : 0, xQueueGenericSend((q), (i), 0, queueSEND_TO_BACK))
#define xQueueSendToBackFromISR(q, i, w) xQueueSendFromISR(q, i, w)
#define xQueueOverwriteFromISR(q, i, w) ((w) ? (*(w) = pdFALSE) : 0, xQueueGenericSend((q), (i), 0, queueOVERWRITE))
BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t ticks);
BaseType_t xQueuePeek(QueueHandle_t q, void *out, TickType_t ticks);
#define xQueueReceiveFromISR(q, o, w) ((w) ? (*(w) = pdFALSE) : 0, xQueueReceive((q), (o), 0))
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q);
#define uxQueueMessagesWaitingFromISR(q) uxQueueMessagesWaiting(q)
UBaseType_t uxQueueSpacesAvailable(QueueHandle_t q);
BaseType_t xQueueGenericReset(QueueHandle_t q, BaseType_t newq);
#define xQueueReset(q) xQueueGenericReset((q), pdFALSE)

SemaphoreHandle_t xSemaphoreCreateBinary(void);
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *s);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s);
SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void);
SemaphoreHandle_t xSemaphoreCreateCounting(UBaseType_t max, UBaseType_t init);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t s, TickType_t ticks);
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t s);
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woke);
BaseType_t xSemaphoreTakeFromISR(SemaphoreHandle_t s, BaseType_t *woke);
UBaseType_t uxSemaphoreGetCount(SemaphoreHandle_t s);
TaskHandle_t xSemaphoreGetMutexHolder(SemaphoreHandle_t s);
#define vSemaphoreDelete(s) vQueueDelete(s)

/* event groups */
struct vf_evgroup;
typedef struct vf_evgroup *EventGroupHandle_t;
typedef uint32_t EventBits_t;
typedef struct { uint8_t opaque[64]; } StaticEventGroup_t;
EventGroupHandle_t xEventGroupCreate(void);
void vEventGroupDelete(EventGroupHandle_t g);
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t b);
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t b);
EventBits_t xEventGroupGetBits(EventGroupHandle_t g);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t b, BaseType_t clear,
                                BaseType_t all, TickType_t ticks);
#define xEventGroupSetBitsFromISR(g, b, w) ((w) ? (*(w) = pdFALSE) : 0, xEventGroupSetBits((g), (b)), pdPASS)

/* ESP-IDF additions (freertos/idf_additions.h): the stack from memory of
   the given caps - on the host every stack is the host's */
BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t stack,
                                           void *arg, UBaseType_t prio, TaskHandle_t *out,
                                           BaseType_t core, UBaseType_t caps);
static inline BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char *name, uint32_t stack,
                                             void *arg, UBaseType_t prio, TaskHandle_t *out,
                                             UBaseType_t caps)
{
    return xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, out, tskNO_AFFINITY, caps);
}
void vTaskDeleteWithCaps(TaskHandle_t t);
QueueHandle_t xQueueCreateWithCaps(UBaseType_t len, UBaseType_t item, UBaseType_t caps);
void vQueueDeleteWithCaps(QueueHandle_t q);
SemaphoreHandle_t xSemaphoreCreateGenericWithCaps(UBaseType_t max, UBaseType_t init, uint8_t type,
                                                  UBaseType_t caps);
#define xSemaphoreCreateBinaryWithCaps(caps) xSemaphoreCreateGenericWithCaps(1, 0, 3, (caps))
#define xSemaphoreCreateMutexWithCaps(caps) xSemaphoreCreateGenericWithCaps(1, 1, 1, (caps))
#define vSemaphoreDeleteWithCaps(s) vQueueDelete(s)

/* the runtime's own */
void vf_task_yield(void);
int vf_core_id(void);
bool vf_in_isr(void);
void vf_isr_enter(void);
void vf_isr_exit(void);
void vf_assert_failed(const char *func, const char *file, int line, const char *expr)
    __attribute__((noreturn));
void *vf_rtos_malloc(size_t n);
void vf_rtos_free(void *p);

#ifdef __cplusplus
}
#endif
