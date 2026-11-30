/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: FreeRTOS on host threads (see inc/vf_rtos.h for what
 * is and is not the device's). */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "vf_rtos.h"
#include "vf_sys.h"
#include "vf.h"

#define PAINT 0xA5
#define HOST_STACK (512 * 1024)   /* the host's frames are not the device's: room */

struct vf_task {
    char name[configMAX_TASK_NAME_LEN];
    UBaseType_t prio;
    BaseType_t core;
    uint32_t stack_bytes;         /* the firmware's ask: the device's stack */
    uint32_t caps;
    TaskFunction_t fn;
    void *arg;
    pthread_t th;
    uint8_t *hstack;              /* the host stack (NULL: a thread not ours) */
    size_t hsize;
    uintptr_t entry_sp;           /* the stack pointer at the task's entry */
    pthread_mutex_t nm;
    pthread_cond_t nc;
    uint32_t nval;
    int nstate;                   /* 0 not waiting, 1 waiting, 2 pending */
    unsigned number;
    bool deleted;
    bool adopted;
    void *tls[4];
    FILE *out;                    /* its stdout (inc/stdio.h): NULL - the console's */
    struct vf_task *next;
};

static pthread_mutex_t s_tasks_m = PTHREAD_MUTEX_INITIALIZER;
static struct vf_task *s_tasks;
static unsigned s_ntasks, s_number;
static __thread struct vf_task *t_self;
static __thread int t_isr;
static pthread_condattr_t s_cattr;
static pthread_mutex_t s_suspend_all = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

/* ------------------------------------------------------------ basics */

void vf_rtos_init(void)
{
    pthread_condattr_init(&s_cattr);
    pthread_condattr_setclock(&s_cattr, CLOCK_MONOTONIC);
}

static void cond_init(pthread_cond_t *c) { pthread_cond_init(c, &s_cattr); }

static void ts_of(int64_t ns, struct timespec *ts)
{
    ts->tv_sec = (time_t)(ns / 1000000000LL);
    ts->tv_nsec = (long)(ns % 1000000000LL);
}

/* wait on c until signalled or the deadline (ns, CLOCK_MONOTONIC; <0:
   forever). true: the deadline passed. */
static bool cwait(pthread_cond_t *c, pthread_mutex_t *m, int64_t deadline)
{
    if (deadline < 0) {
        pthread_cond_wait(c, m);
        return false;
    }
    struct timespec ts;
    ts_of(deadline, &ts);
    return pthread_cond_timedwait(c, m, &ts) == ETIMEDOUT;
}

static int64_t deadline_of(TickType_t ticks)
{
    if (ticks == portMAX_DELAY) return -1;
    return vf_tick_deadline_ns(ticks);
}

void vf_assert_failed(const char *func, const char *file, int line, const char *expr)
{
    const char *b = strrchr(file, '/');
    char d[256];
    snprintf(d, sizeof(d), "assert failed: %s %s:%d (%s)", func, b ? b + 1 : file, line, expr);
    vf_panic("assert", d);
}

static void need_task_context(const char *what)
{
    if (t_isr) {
        char d[160];
        snprintf(d, sizeof(d), "%s called from an ISR", what);
        vf_assert_failed(what, "vf_rtos.c", __LINE__, "!xPortInIsrContext()");
    }
}

bool vf_in_isr(void) { return t_isr > 0; }
void vf_isr_enter(void) { t_isr++; }
void vf_isr_exit(void) { t_isr--; }

int vf_core_id(void)
{
    struct vf_task *t = t_self;
    if (!t || t->core == tskNO_AFFINITY || t->core < 0 || t->core > 1) return 0;
    return (int)t->core;
}

void vf_task_yield(void) { sched_yield(); }

void vf_mux_init(portMUX_TYPE *m)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->m, &a);
    pthread_mutexattr_destroy(&a);
}
/* (0.76.0-rc2) on the panel a critical section is a spinlock with this
   core's interrupts off, and a task cannot block in one - here it is a
   mutex, and would let it. Each thread counts its depth, and a call that
   takes a FreeRTOS mutex on the panel (the TSF read: the Wi-Fi API's)
   ends this panel inside one: 0.74.1's live lane read the TSF under its
   lock, and the first cast on the panels panicked two of them */
static __thread int t_crit;
void vf_mux_enter(portMUX_TYPE *m) { pthread_mutex_lock(&m->m); t_crit++; }
void vf_mux_exit(portMUX_TYPE *m) { t_crit--; pthread_mutex_unlock(&m->m); }
void vf_may_block(const char *what)
{
    if (t_crit > 0)
        vf_fatal("%s inside a critical section (it takes a mutex on the panel)", what);
}

void *vf_rtos_malloc(size_t n) { return vf_heap_alloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, false); }
void vf_rtos_free(void *p) { vf_heap_free(p); }

/* ------------------------------------------------------------ tasks */

static struct vf_task *task_new(const char *name, UBaseType_t prio, BaseType_t core,
                                uint32_t stack, uint32_t caps)
{
    struct vf_task *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    snprintf(t->name, sizeof(t->name), "%s", name ? name : "");
    t->prio = prio;
    t->core = core;
    t->stack_bytes = stack;
    t->caps = caps;
    pthread_mutex_init(&t->nm, NULL);
    cond_init(&t->nc);
    pthread_mutex_lock(&s_tasks_m);
    t->number = ++s_number;
    t->next = s_tasks;
    s_tasks = t;
    s_ntasks++;
    pthread_mutex_unlock(&s_tasks_m);
    return t;
}

static void task_unlink(struct vf_task *t)
{
    pthread_mutex_lock(&s_tasks_m);
    for (struct vf_task **p = &s_tasks; *p; p = &(*p)->next) {
        if (*p == t) {
            *p = t->next;
            s_ntasks--;
            break;
        }
    }
    pthread_mutex_unlock(&s_tasks_m);
}

static void *task_entry(void *arg)
{
    struct vf_task *t = arg;
    volatile uint8_t here = 0;
    t->entry_sp = (uintptr_t)&here;
    t_self = t;
    pthread_setname_np(pthread_self(), t->name[0] ? t->name : "task");
    t->fn(t->arg);
    /* a FreeRTOS task must not return: IDF asserts ("task returned") */
    char d[96];
    snprintf(d, sizeof(d), "task '%s' returned from its function", t->name);
    vf_panic("task returned", d);
    return NULL;
}

static BaseType_t task_start(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                             UBaseType_t prio, TaskHandle_t *out, BaseType_t core, uint32_t caps)
{
    if (!fn) return pdFAIL;
    struct vf_task *t = task_new(name, prio, core, stack, caps);
    if (!t) return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    t->fn = fn;
    t->arg = arg;
    t->hsize = HOST_STACK;
    t->hstack = mmap(NULL, t->hsize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (t->hstack == MAP_FAILED) vf_fatal("no host stack for task '%s'", t->name);
    memset(t->hstack, PAINT, t->hsize);
    vf_heap_stack(stack, caps, true);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstack(&a, t->hstack, t->hsize);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (out) *out = t;            /* before it runs: the firmware may read it at once */
    int e = pthread_create(&t->th, &a, task_entry, t);
    pthread_attr_destroy(&a);
    if (e) vf_fatal("pthread_create for task '%s': %s", t->name, strerror(e));
    return pdPASS;
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                   UBaseType_t prio, TaskHandle_t *out, BaseType_t core)
{
    return task_start(fn, name, stack, arg, prio, out, core, MALLOC_CAP_INTERNAL);
}

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                       UBaseType_t prio, TaskHandle_t *out)
{
    return task_start(fn, name, stack, arg, prio, out, tskNO_AFFINITY, MALLOC_CAP_INTERNAL);
}

BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t stack,
                                           void *arg, UBaseType_t prio, TaskHandle_t *out,
                                           BaseType_t core, UBaseType_t caps)
{
    return task_start(fn, name, stack, arg, prio, out, core, caps);
}

TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
                                           void *arg, UBaseType_t prio, StackType_t *stackbuf,
                                           StaticTask_t *tcb, BaseType_t core)
{
    (void)tcb;
    if (!stackbuf || !tcb) return NULL;
    TaskHandle_t h = NULL;
    /* the firmware's static stack is its own memory: no heap taken */
    if (task_start(fn, name, stack, arg, prio, &h, core, 0) != pdPASS) return NULL;
    return h;
}

TaskHandle_t xTaskCreateStatic(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                               UBaseType_t prio, StackType_t *stackbuf, StaticTask_t *tcb)
{
    return xTaskCreateStaticPinnedToCore(fn, name, stack, arg, prio, stackbuf, tcb, tskNO_AFFINITY);
}

void vf_rtos_adopt(const char *name, unsigned prio)
{
    if (t_self) return;
    struct vf_task *t = task_new(name, prio, tskNO_AFFINITY, 0, 0);
    if (!t) vf_fatal("no memory");
    t->adopted = true;
    t->th = pthread_self();
    t_self = t;
}

static struct vf_task *self_or_adopt(void)
{
    if (!t_self) {
        char nm[16];
        if (pthread_getname_np(pthread_self(), nm, sizeof(nm))) snprintf(nm, sizeof(nm), "thread");
        vf_rtos_adopt(nm, 0);
    }
    return t_self;
}

void vTaskDelete(TaskHandle_t t)
{
    struct vf_task *me = t_self;
    if (t && t != me) {
        /* the firmware deletes only itself; deleting another task cannot
           be done to a host thread safely */
        vf_panic("vTaskDelete", "vTaskDelete of another task: not supported by the virtual fleet");
    }
    if (!me) pthread_exit(NULL);
    me->deleted = true;
    task_unlink(me);
    if (!me->adopted) vf_heap_stack(me->stack_bytes, me->caps, false);
    /* the host stack stays mapped: this thread still runs on it until
       pthread_exit returns into glibc; a few hundred KB per deleted task */
    t_self = NULL;
    pthread_exit(NULL);
}

void vTaskDeleteWithCaps(TaskHandle_t t) { vTaskDelete(t); }

void vTaskDelay(TickType_t ticks)
{
    need_task_context("vTaskDelay");
    if (ticks == 0) {
        sched_yield();
        return;
    }
    vf_sleep_until_ns(vf_tick_deadline_ns(ticks));
}

BaseType_t xTaskDelayUntil(TickType_t *prev, TickType_t inc)
{
    need_task_context("xTaskDelayUntil");
    TickType_t now = vf_ticks();
    TickType_t wake = *prev + inc;
    bool should;
    /* FreeRTOS's wrap-aware test (tasks.c xTaskDelayUntil) */
    if (now < *prev) should = (wake < *prev) && (wake > now);
    else should = (wake < *prev) || (wake > now);
    *prev = wake;
    if (!should) return pdFALSE;
    vf_sleep_until_ns(vf_tick_deadline_ns(wake - now));
    return pdTRUE;
}

TickType_t xTaskGetTickCount(void) { return vf_ticks(); }
TickType_t xTaskGetTickCountFromISR(void) { return vf_ticks(); }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return self_or_adopt(); }
TaskHandle_t xTaskGetCurrentTaskHandleForCore(BaseType_t core) { (void)core; return self_or_adopt(); }
TaskHandle_t xTaskGetIdleTaskHandleForCore(BaseType_t core) { (void)core; return NULL; }

TaskHandle_t xTaskGetHandle(const char *name)
{
    TaskHandle_t r = NULL;
    pthread_mutex_lock(&s_tasks_m);
    for (struct vf_task *t = s_tasks; t; t = t->next)
        if (!strcmp(t->name, name)) { r = t; break; }
    pthread_mutex_unlock(&s_tasks_m);
    return r;
}

char *pcTaskGetName(TaskHandle_t t)
{
    struct vf_task *x = t ? t : self_or_adopt();
    return x->name;
}

const char *vf_task_name_self(void) { return t_self ? t_self->name : "?"; }

/* newlib's stdout, one per task (inc/stdio.h): a task's own until it sets
   another, the console's (the process's stdout) to start with - as IDF
   gives each new task's reent the global one */
FILE **vf_task_stdout(void)
{
    struct vf_task *t = self_or_adopt();
    if (!t->out) t->out = stdout;
    return &t->out;
}

int vf_puts(const char *s)
{
    FILE *f = *vf_task_stdout();
    flockfile(f);                 /* the line whole, as glibc's puts */
    int r = fputs_unlocked(s, f) == EOF || fputc_unlocked('\n', f) == EOF ? EOF : 1;
    funlockfile(f);
    return r;
}

/* what the firmware sees of the task list: its own tasks and IDF's that
   the runtime plays (sys_evt, esp_timer) - not a thread the runtime
   adopted, nor the runtime's own tasks ("vf_..." - the radio and the
   network: the device's wifi, tiT and IDLE tasks are not modelled) */
static bool listed(const struct vf_task *t)
{
    return !(t->adopted && !t->stack_bytes) && strncmp(t->name, "vf_", 3) != 0;
}

UBaseType_t uxTaskGetNumberOfTasks(void)
{
    pthread_mutex_lock(&s_tasks_m);
    UBaseType_t n = 0;
    for (struct vf_task *t = s_tasks; t; t = t->next)
        n += listed(t);
    pthread_mutex_unlock(&s_tasks_m);
    return n;
}

/* bytes of the device's stack never used: the deepest the task's host
   frames went below its entry, against what it asked for. The host's
   frames (i386 GCC, glibc) are not the device's (Xtensa GCC, newlib):
   inlining differs, and a path can measure kilobytes deeper here - rc11's
   first boot: the main task's identity mint 5.2 KB on the host, 3.0 KB
   the device's worst case (tools/gates' stackcheck reads the device's
   compiled frames). A hint, not the device's figure. */
static uint32_t task_depth(struct vf_task *t)
{
    if (!t->hstack || !t->entry_sp) return 0;
    const uint8_t *lo = t->hstack;
    size_t i = 0;
    while (i < t->hsize && lo[i] == PAINT) i++;
    uintptr_t deepest = (uintptr_t)lo + i;
    return deepest >= t->entry_sp ? 0 : (uint32_t)(t->entry_sp - deepest);
}

static uint32_t task_hw(struct vf_task *t)
{
    uint32_t used = task_depth(t);
    return used >= t->stack_bytes ? 0 : t->stack_bytes - used;
}

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t t)
{
    struct vf_task *x = t ? t : self_or_adopt();
    return task_hw(x);
}

UBaseType_t uxTaskGetSystemState(TaskStatus_t *out, UBaseType_t n, uint32_t *total)
{
    UBaseType_t i = 0;
    pthread_mutex_lock(&s_tasks_m);
    for (struct vf_task *t = s_tasks; t && i < n; t = t->next) {
        if (!listed(t)) continue;
        TaskStatus_t *s = &out[i++];
        memset(s, 0, sizeof(*s));
        s->xHandle = t;
        s->pcTaskName = t->name;
        s->xTaskNumber = t->number;
        s->eCurrentState = t == t_self ? eRunning : eBlocked;
        s->uxCurrentPriority = t->prio;
        s->uxBasePriority = t->prio;
        s->pxStackBase = t->hstack;
        s->usStackHighWaterMark = task_hw(t);
        s->xCoreID = t->core;
    }
    pthread_mutex_unlock(&s_tasks_m);
    if (total) *total = 0;
    return i;
}

UBaseType_t uxTaskPriorityGet(TaskHandle_t t) { return (t ? t : self_or_adopt())->prio; }
void vTaskPrioritySet(TaskHandle_t t, UBaseType_t prio) { (t ? t : self_or_adopt())->prio = prio; }
BaseType_t xTaskGetCoreID(TaskHandle_t t) { return (t ? t : self_or_adopt())->core; }
eTaskState eTaskGetState(TaskHandle_t t)
{
    struct vf_task *x = t;
    if (!x) return eInvalid;
    if (x == t_self) return eRunning;
    return x->deleted ? eDeleted : eBlocked;
}

void vTaskSuspendAll(void) { pthread_mutex_lock(&s_suspend_all); }
BaseType_t xTaskResumeAll(void) { pthread_mutex_unlock(&s_suspend_all); return pdFALSE; }
BaseType_t xTaskGetSchedulerState(void) { return taskSCHEDULER_RUNNING; }

void vTaskSetThreadLocalStoragePointer(TaskHandle_t t, BaseType_t i, void *v)
{
    if (i >= 0 && i < 4) (t ? t : self_or_adopt())->tls[i] = v;
}
void *pvTaskGetThreadLocalStoragePointer(TaskHandle_t t, BaseType_t i)
{
    return (i >= 0 && i < 4) ? (t ? t : self_or_adopt())->tls[i] : NULL;
}

/* ------------------------------------------------------------ notifications */

BaseType_t xTaskGenericNotify(TaskHandle_t t, UBaseType_t idx, uint32_t v, eNotifyAction a,
                              uint32_t *prev)
{
    (void)idx;
    if (!t) vf_assert_failed("xTaskGenericNotify", "tasks.c", 0, "xTaskToNotify");
    BaseType_t r = pdPASS;
    pthread_mutex_lock(&t->nm);
    if (prev) *prev = t->nval;
    int was = t->nstate;
    t->nstate = 2;
    switch (a) {
    case eSetBits: t->nval |= v; break;
    case eIncrement: t->nval++; break;
    case eSetValueWithOverwrite: t->nval = v; break;
    case eSetValueWithoutOverwrite:
        if (was != 2) t->nval = v;
        else r = pdFAIL;
        break;
    case eNoAction: break;
    }
    pthread_cond_broadcast(&t->nc);
    pthread_mutex_unlock(&t->nm);
    return r;
}

uint32_t ulTaskGenericNotifyTake(UBaseType_t idx, BaseType_t clear, TickType_t ticks)
{
    (void)idx;
    need_task_context("ulTaskNotifyTake");
    struct vf_task *t = self_or_adopt();
    int64_t dl = deadline_of(ticks);
    pthread_mutex_lock(&t->nm);
    if (t->nval == 0 && ticks) {
        t->nstate = 1;
        while (t->nval == 0)
            if (cwait(&t->nc, &t->nm, dl)) break;
    }
    uint32_t v = t->nval;
    if (v) t->nval = clear ? 0 : v - 1;
    t->nstate = 0;
    pthread_mutex_unlock(&t->nm);
    return v;
}

BaseType_t xTaskGenericNotifyWait(UBaseType_t idx, uint32_t clr_entry, uint32_t clr_exit,
                                  uint32_t *val, TickType_t ticks)
{
    (void)idx;
    need_task_context("xTaskNotifyWait");
    struct vf_task *t = self_or_adopt();
    int64_t dl = deadline_of(ticks);
    BaseType_t r;
    pthread_mutex_lock(&t->nm);
    if (t->nstate != 2) {
        t->nval &= ~clr_entry;
        t->nstate = 1;
        while (t->nstate != 2 && ticks)
            if (cwait(&t->nc, &t->nm, dl)) break;
    }
    if (val) *val = t->nval;
    if (t->nstate == 2) {
        t->nval &= ~clr_exit;
        r = pdTRUE;
    } else {
        r = pdFALSE;
    }
    t->nstate = 0;
    pthread_mutex_unlock(&t->nm);
    return r;
}

BaseType_t xTaskGenericNotifyStateClear(TaskHandle_t t, UBaseType_t idx)
{
    (void)idx;
    struct vf_task *x = t ? t : self_or_adopt();
    pthread_mutex_lock(&x->nm);
    BaseType_t r = x->nstate == 2;
    x->nstate = 0;
    pthread_mutex_unlock(&x->nm);
    return r;
}

/* ------------------------------------------------------------ queues */

enum { Q_QUEUE, Q_MUTEX, Q_COUNTING, Q_BINARY, Q_RECURSIVE };

struct vf_queue {
    bool is_static;             /* in the firmware's StaticQueue_t: never freed */
    uint32_t caps;              /* the heap the device took it from (0: none) */
    pthread_mutex_t m;
    pthread_cond_t can_get, can_put;
    uint8_t *buf;
    UBaseType_t len, item, count, head;
    int type;
    struct vf_task *holder;
    UBaseType_t rec;
    bool caps_psram;
};

_Static_assert(sizeof(struct vf_queue) <= sizeof(StaticQueue_t), "StaticQueue_t too small");

/* storage: the firmware's StaticQueue_t (a static queue or semaphore -
   often on the caller's stack, made again each call: it must cost nothing
   and leak nothing), or NULL: from the heap. sbuf: a static queue's items. */
static QueueHandle_t q_new(UBaseType_t len, UBaseType_t item, int type, uint32_t caps, void *storage,
                           uint8_t *sbuf)
{
    struct vf_queue *q = storage ? storage : calloc(1, sizeof(*q));
    if (!q) return NULL;
    memset(q, 0, sizeof(*q));
    q->is_static = storage != NULL;
    pthread_mutex_init(&q->m, NULL);
    cond_init(&q->can_get);
    cond_init(&q->can_put);
    q->len = len;
    q->item = item;
    q->type = type;
    if (item) {
        q->buf = sbuf ? sbuf : calloc(len, item);
        if (!q->buf) {
            if (!q->is_static) free(q);
            return NULL;
        }
    }
    q->caps = storage ? 0 : (caps ? caps : MALLOC_CAP_INTERNAL);
    q->caps_psram = (q->caps & MALLOC_CAP_SPIRAM) != 0;
    /* the device's queue: its storage and a control block from the heap */
    if (q->caps) vf_heap_stack((size_t)len * item + 80, q->caps, true);
    return q;
}

QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item)
{
    if (!len) return NULL;
    return q_new(len, item, Q_QUEUE, MALLOC_CAP_INTERNAL, NULL, NULL);
}
QueueHandle_t xQueueCreateStatic(UBaseType_t len, UBaseType_t item, uint8_t *buf, StaticQueue_t *s)
{
    if (!s || (item && !buf)) return NULL;
    return q_new(len, item, Q_QUEUE, 0, s, buf);
}
QueueHandle_t xQueueCreateWithCaps(UBaseType_t len, UBaseType_t item, UBaseType_t caps)
{
    return q_new(len, item, Q_QUEUE, caps, NULL, NULL);
}
void vQueueDelete(QueueHandle_t q)
{
    if (!q) return;
    if (q->caps) vf_heap_stack((size_t)q->len * q->item + 80, q->caps, false);
    pthread_mutex_destroy(&q->m);
    if (q->is_static) return;
    free(q->buf);
    free(q);
}
void vQueueDeleteWithCaps(QueueHandle_t q) { vQueueDelete(q); }

static bool q_full(struct vf_queue *q) { return q->count >= q->len; }

BaseType_t xQueueGenericSend(QueueHandle_t q, const void *item, TickType_t ticks, BaseType_t pos)
{
    if (!q) vf_assert_failed("xQueueGenericSend", "queue.c", 0, "pxQueue");
    if (ticks && t_isr) need_task_context("xQueueGenericSend (blocking)");
    int64_t dl = deadline_of(ticks);
    pthread_mutex_lock(&q->m);
    if (q->type == Q_MUTEX || q->type == Q_RECURSIVE) {
        /* a give: CONFIG_FREERTOS_CHECK_MUTEX_GIVEN_BY_OWNER */
        if (q->holder && q->holder != t_self) {
            pthread_mutex_unlock(&q->m);
            vf_assert_failed("xQueueGenericSend", "queue.c", 0,
                             "pxQueue->u.xSemaphore.xMutexHolder == xTaskGetCurrentTaskHandle()");
        }
        if (q->count >= 1) {
            pthread_mutex_unlock(&q->m);
            return pdFAIL;
        }
        q->count = 1;
        q->holder = NULL;
        pthread_cond_broadcast(&q->can_get);
        pthread_mutex_unlock(&q->m);
        return pdPASS;
    }
    if (pos != queueOVERWRITE) {
        while (q_full(q)) {
            if (!ticks || cwait(&q->can_put, &q->m, dl)) {
                if (q_full(q)) {
                    pthread_mutex_unlock(&q->m);
                    return errQUEUE_FULL;
                }
            }
        }
    }
    if (q->item) {
        if (pos == queueOVERWRITE) {
            if (q->len != 1) vf_assert_failed("xQueueOverwrite", "queue.c", 0, "uxLength == 1");
            memcpy(q->buf, item, q->item);
            q->head = 0;
            q->count = 1;
        } else if (pos == queueSEND_TO_FRONT) {
            q->head = (q->head + q->len - 1) % q->len;
            memcpy(q->buf + (size_t)q->head * q->item, item, q->item);
            q->count++;
        } else {
            UBaseType_t tail = (q->head + q->count) % q->len;
            memcpy(q->buf + (size_t)tail * q->item, item, q->item);
            q->count++;
        }
    } else {
        q->count++;
    }
    pthread_cond_broadcast(&q->can_get);
    pthread_mutex_unlock(&q->m);
    return pdPASS;
}

static BaseType_t q_get(QueueHandle_t q, void *out, TickType_t ticks, bool peek)
{
    if (!q) vf_assert_failed("xQueueReceive", "queue.c", 0, "pxQueue");
    if (ticks && t_isr) need_task_context("xQueueReceive (blocking)");
    int64_t dl = deadline_of(ticks);
    pthread_mutex_lock(&q->m);
    while (q->count == 0) {
        if (!ticks || cwait(&q->can_get, &q->m, dl)) {
            if (q->count == 0) {
                pthread_mutex_unlock(&q->m);
                return pdFALSE;
            }
        }
    }
    if (q->item && out) memcpy(out, q->buf + (size_t)q->head * q->item, q->item);
    if (!peek) {
        if (q->item) q->head = (q->head + 1) % q->len;
        q->count--;
        if (q->type == Q_MUTEX || q->type == Q_RECURSIVE) q->holder = self_or_adopt();
        pthread_cond_broadcast(&q->can_put);
    }
    pthread_mutex_unlock(&q->m);
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t ticks) { return q_get(q, out, ticks, false); }
BaseType_t xQueuePeek(QueueHandle_t q, void *out, TickType_t ticks) { return q_get(q, out, ticks, true); }

UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q)
{
    pthread_mutex_lock(&q->m);
    UBaseType_t n = q->count;
    pthread_mutex_unlock(&q->m);
    return n;
}
UBaseType_t uxQueueSpacesAvailable(QueueHandle_t q)
{
    pthread_mutex_lock(&q->m);
    UBaseType_t n = q->len - q->count;
    pthread_mutex_unlock(&q->m);
    return n;
}
BaseType_t xQueueGenericReset(QueueHandle_t q, BaseType_t newq)
{
    (void)newq;
    pthread_mutex_lock(&q->m);
    q->count = 0;
    q->head = 0;
    pthread_cond_broadcast(&q->can_put);
    pthread_mutex_unlock(&q->m);
    return pdPASS;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void) { return q_new(1, 0, Q_BINARY, MALLOC_CAP_INTERNAL, NULL, NULL); }
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *s)
{
    return s ? q_new(1, 0, Q_BINARY, 0, s, NULL) : NULL;
}
SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    QueueHandle_t q = q_new(1, 0, Q_MUTEX, MALLOC_CAP_INTERNAL, NULL, NULL);
    if (q) q->count = 1;
    return q;
}
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s)
{
    QueueHandle_t q = s ? q_new(1, 0, Q_MUTEX, 0, s, NULL) : NULL;
    if (q) q->count = 1;
    return q;
}
SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void)
{
    QueueHandle_t q = q_new(1, 0, Q_RECURSIVE, MALLOC_CAP_INTERNAL, NULL, NULL);
    if (q) q->count = 1;
    return q;
}
SemaphoreHandle_t xSemaphoreCreateCounting(UBaseType_t max, UBaseType_t init)
{
    QueueHandle_t q = q_new(max, 0, Q_COUNTING, MALLOC_CAP_INTERNAL, NULL, NULL);
    if (q) q->count = init;
    return q;
}
SemaphoreHandle_t xSemaphoreCreateGenericWithCaps(UBaseType_t max, UBaseType_t init, uint8_t type,
                                                  UBaseType_t caps)
{
    int t = type == 1 ? Q_MUTEX : type == 4 ? Q_RECURSIVE : type == 2 ? Q_COUNTING : Q_BINARY;
    QueueHandle_t q = q_new(max ? max : 1, 0, t, caps, NULL, NULL);
    if (q) q->count = init;
    return q;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    if (s && (s->type == Q_MUTEX || s->type == Q_RECURSIVE) && t_isr)
        vf_assert_failed("xSemaphoreTake", "queue.c", 0, "a mutex taken in an ISR");
    if (s && s->type == Q_MUTEX && s->holder && s->holder == t_self && ticks == portMAX_DELAY) {
        /* the device would block forever on its own mutex: say so */
        char d[96];
        snprintf(d, sizeof(d), "task '%s' takes a mutex it holds (deadlock)", t_self->name);
        vf_panic("deadlock", d);
    }
    return q_get(s, NULL, ticks, false);
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { return xQueueGenericSend(s, NULL, 0, queueSEND_TO_BACK); }
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woke)
{
    if (woke) *woke = pdFALSE;
    if (s && (s->type == Q_MUTEX || s->type == Q_RECURSIVE))
        vf_assert_failed("xSemaphoreGiveFromISR", "queue.c", 0, "a mutex given from an ISR");
    return xQueueGenericSend(s, NULL, 0, queueSEND_TO_BACK);
}
BaseType_t xSemaphoreTakeFromISR(SemaphoreHandle_t s, BaseType_t *woke)
{
    if (woke) *woke = pdFALSE;
    return q_get(s, NULL, 0, false);
}
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t s, TickType_t ticks)
{
    pthread_mutex_lock(&s->m);
    if (s->holder == self_or_adopt()) {
        s->rec++;
        pthread_mutex_unlock(&s->m);
        return pdTRUE;
    }
    pthread_mutex_unlock(&s->m);
    if (q_get(s, NULL, ticks, false) != pdTRUE) return pdFALSE;
    pthread_mutex_lock(&s->m);
    s->rec = 1;
    pthread_mutex_unlock(&s->m);
    return pdTRUE;
}
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t s)
{
    pthread_mutex_lock(&s->m);
    if (s->holder != t_self || !t_self) {
        pthread_mutex_unlock(&s->m);
        return pdFAIL;
    }
    if (--s->rec > 0) {
        pthread_mutex_unlock(&s->m);
        return pdTRUE;
    }
    pthread_mutex_unlock(&s->m);
    return xQueueGenericSend(s, NULL, 0, queueSEND_TO_BACK);
}
UBaseType_t uxSemaphoreGetCount(SemaphoreHandle_t s) { return uxQueueMessagesWaiting(s); }
TaskHandle_t xSemaphoreGetMutexHolder(SemaphoreHandle_t s)
{
    pthread_mutex_lock(&s->m);
    TaskHandle_t h = s->holder;
    pthread_mutex_unlock(&s->m);
    return h;
}

/* ------------------------------------------------------------ event groups */

struct vf_evgroup {
    pthread_mutex_t m;
    pthread_cond_t c;
    EventBits_t bits;
};

EventGroupHandle_t xEventGroupCreate(void)
{
    struct vf_evgroup *g = calloc(1, sizeof(*g));
    if (!g) return NULL;
    pthread_mutex_init(&g->m, NULL);
    cond_init(&g->c);
    return g;
}
void vEventGroupDelete(EventGroupHandle_t g)
{
    if (!g) return;
    pthread_mutex_destroy(&g->m);
    free(g);
}
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t b)
{
    pthread_mutex_lock(&g->m);
    g->bits |= b;
    EventBits_t r = g->bits;
    pthread_cond_broadcast(&g->c);
    pthread_mutex_unlock(&g->m);
    return r;
}
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t b)
{
    pthread_mutex_lock(&g->m);
    EventBits_t r = g->bits;
    g->bits &= ~b;
    pthread_mutex_unlock(&g->m);
    return r;
}
EventBits_t xEventGroupGetBits(EventGroupHandle_t g)
{
    pthread_mutex_lock(&g->m);
    EventBits_t r = g->bits;
    pthread_mutex_unlock(&g->m);
    return r;
}
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t b, BaseType_t clear,
                                BaseType_t all, TickType_t ticks)
{
    need_task_context("xEventGroupWaitBits");
    int64_t dl = deadline_of(ticks);
    pthread_mutex_lock(&g->m);
    for (;;) {
        bool ok = all ? (g->bits & b) == b : (g->bits & b) != 0;
        if (ok) {
            EventBits_t r = g->bits;
            if (clear) g->bits &= ~b;
            pthread_mutex_unlock(&g->m);
            return r;
        }
        if (!ticks || cwait(&g->c, &g->m, dl)) {
            ok = all ? (g->bits & b) == b : (g->bits & b) != 0;
            if (!ok) {
                EventBits_t r = g->bits;
                pthread_mutex_unlock(&g->m);
                return r;
            }
        }
    }
}

/* ------------------------------------------------------------ for the runner */

void vf_rtos_dump(FILE *f)
{
    pthread_mutex_lock(&s_tasks_m);
    for (struct vf_task *t = s_tasks; t; t = t->next)
        fprintf(f, "  %-16s prio %2u core %d stack %5u hw %5u (host depth %u)%s\n", t->name, t->prio,
                t->core == tskNO_AFFINITY ? -1 : (int)t->core, t->stack_bytes, task_hw(t),
                task_depth(t), t->adopted ? " (runtime)" : "");
    pthread_mutex_unlock(&s_tasks_m);
}
