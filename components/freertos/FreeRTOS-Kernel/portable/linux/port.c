/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/queue.h>
#include <time.h>
#include "string.h"
#include "FreeRTOS.h"
#include "task.h"
#include "utils/wait_for_event.h"
#include "esp_private/freertos_linux_coop_syscalls.h"
#include "utils/linux_port_utils.h"

#define FREERTOS_SIM_TICK_PERIOD_US (1000000 / CONFIG_FREERTOS_HZ)

/* Sent to a task's thread to stop it when the tick or an interrupt switches its task out */
#define LINUX_PORT_STOP_SIGNAL SIGUSR2

typedef struct thread {
    const char *name;
    pthread_t pthread;
    TaskFunction_t pxCode;
    void *pvParams;
    bool is_dying;
    bool yield_needed;
    struct event *ev;
    /* Whether the thread may run its task: set when the task is switched in, and cleared
     * when it is switched out and the thread has stopped running it */
    bool running;
    /* Set to have the thread stop running its task, which it does in linux_port_take_stop() */
    bool stop_requested;
    /* How deep the thread is in port code that holds one of the port's own locks without
     * s_port_mutex; a stop waits for it to leave */
    unsigned lock_depth;
    /* vPortDeferSwitches() nesting, and whether a switch waits for it to end */
    unsigned switch_deferrals;
    bool switch_deferred;
    uint64_t switch_deferred_since_ns;
} thread_t;

typedef struct task_thread_node {
    TaskHandle_t handle;
    thread_t *thread;
    SLIST_ENTRY(task_thread_node) next;
} task_thread_node_t;


static SLIST_HEAD(task_thread_node_ll, task_thread_node) s_task_thread_list = SLIST_HEAD_INITIALIZER(task_thread_node);
static pthread_mutex_t s_thread_map_mutex = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t s_port_mutex;
static pthread_t s_scheduler_thread;
static bool s_scheduler_started = false;
static int s_ux_critical_nesting = 0;

/* Signalled as a thread stops running its task, for the thread that stops it */
static pthread_mutex_t s_stop_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_stop_cond = PTHREAD_COND_INITIALIZER;

/* Set by vPortHaltScheduling(): the tick and interrupt threads leave the tasks as they are */
static bool s_halted = false;

static PortSwitchDeferralStats_t s_switch_deferral_stats;

/* TLS flag: true only when inside a real FreeRTOS task pthread */
static __thread bool s_in_freertos_task = false;
/* The thread item of the FreeRTOS task a pthread runs, if it runs one. A key rather than
 * __thread: GCC's emulated TLS allocates on a thread's first access to each variable, and
 * vPortDeferSwitches() runs inside the host image's allocations. */
static pthread_key_t s_thread_key;
static pthread_once_t s_thread_key_once = PTHREAD_ONCE_INIT;
static bool s_thread_key_created = false;
static void linux_port_create_thread_key(void);
static thread_t *linux_port_this_thread(void);

/* Simulated interrupts: a bit in a pending register for each, and the handler set for it.
 * They are taken on a thread of their own, as the tick is, which holds s_port_mutex while
 * the handlers run: a task's critical section defers them to its end, as on a CPU. */
static uint32_t (*s_interrupt_handlers[portMAX_INTERRUPTS])(void);
static uint32_t s_pending_interrupts;
static pthread_mutex_t s_interrupt_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_interrupt_cond = PTHREAD_COND_INITIALIZER;
static pthread_t s_interrupt_thread;
/* TLS flag: true only on the thread that takes simulated interrupts */
static __thread bool s_in_isr = false;
/* Set by a handler that yields from the ISR: the switch is made once they all return. */
static bool s_isr_switch_required = false;

bool linux_port_in_freertos_task(void)
{
    return s_in_freertos_task;
}

static void linux_port_initialize_mutexes(void)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s_port_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
}

static void linux_port_fatal_error(const char *msg, int err)
{
    fprintf(stderr, "%s: %s\n", msg, strerror(err));
    abort();
}

/*
 * A task's thread runs the task only while the task is switched in, as only one task runs
 * on a CPU. A task blocking or yielding switches itself out and its thread parks. When the
 * tick or an interrupt switches a task out instead, the thread that makes the switch stops
 * the task's thread: it sends it LINUX_PORT_STOP_SIGNAL, whose handler parks the thread
 * wherever the task is, and lets the task switched in run only once that thread has parked.
 * The thread returns from the handler when its task is switched in again.
 *
 * The thread that stops another holds s_port_mutex until it has stopped, so a task is never
 * stopped in a critical section. Where a task's thread holds another lock of the port's own
 * (its thread list's, its event's, the simulated interrupts') it is between
 * linux_port_lock_region_enter() and linux_port_lock_region_exit(), and a stop that arrives
 * there takes effect when it leaves. That the task may hold a lock of the host's own instead
 * is for vPortDeferSwitches() to prevent.
 */

/* Waits until the thread's task is switched in. Not on the event alone: a wake from a switch
 * in that the thread did not wait for, as it was on its way to park, must not release it once
 * its task is switched out again. */
static void linux_port_park(thread_t *thread)
{
    while (!__atomic_load_n(&thread->running, __ATOMIC_ACQUIRE)) {
        event_wait(thread->ev);
    }
}

/* Stops the calling task's thread, if asked to, until its task is switched in again. Outside
 * any lock region. */
static void linux_port_take_stop(thread_t *thread)
{
    while (__atomic_load_n(&thread->stop_requested, __ATOMIC_ACQUIRE)) {
        /* In a region, so that the handler leaves the request to this loop */
        __atomic_add_fetch(&thread->lock_depth, 1, __ATOMIC_RELAXED);
        __atomic_signal_fence(__ATOMIC_SEQ_CST);
        if (__atomic_exchange_n(&thread->stop_requested, false, __ATOMIC_ACQ_REL)) {
            pthread_mutex_lock(&s_stop_mutex);
            __atomic_store_n(&thread->running, false, __ATOMIC_RELEASE);
            pthread_cond_broadcast(&s_stop_cond);
            pthread_mutex_unlock(&s_stop_mutex);
            linux_port_park(thread);
        }
        __atomic_signal_fence(__ATOMIC_SEQ_CST);
        __atomic_sub_fetch(&thread->lock_depth, 1, __ATOMIC_RELAXED);
        __atomic_signal_fence(__ATOMIC_SEQ_CST);
    }
}

static void linux_port_stop_handler(int sig)
{
    (void)sig;
    const int saved_errno = errno;
    thread_t *thread = linux_port_this_thread();
    if (thread != NULL && __atomic_load_n(&thread->lock_depth, __ATOMIC_RELAXED) == 0) {
        linux_port_take_stop(thread);
    }
    errno = saved_errno;
}

static void linux_port_setup_stop_signal(void)
{
    struct sigaction sa = { 0 };
    sa.sa_handler = linux_port_stop_handler;
    sigemptyset(&sa.sa_mask);
    /* A system call the task was in when stopped is made again where the host allows */
    sa.sa_flags = SA_RESTART;
    if (sigaction(LINUX_PORT_STOP_SIGNAL, &sa, NULL) != 0) {
        linux_port_fatal_error("sigaction", errno);
    }
}

/* Called by the task's thread itself, if it is one */
static thread_t *linux_port_lock_region_enter(thread_t *thread)
{
    if (thread != NULL) {
        __atomic_add_fetch(&thread->lock_depth, 1, __ATOMIC_RELAXED);
        __atomic_signal_fence(__ATOMIC_SEQ_CST);
    }
    return thread;
}

static void linux_port_lock_region_exit(thread_t *thread)
{
    if (thread != NULL) {
        __atomic_signal_fence(__ATOMIC_SEQ_CST);
        if (__atomic_sub_fetch(&thread->lock_depth, 1, __ATOMIC_RELAXED) == 0) {
            __atomic_signal_fence(__ATOMIC_SEQ_CST);
            linux_port_take_stop(thread);
        }
    }
}

/* Parks the calling task's thread until its task is switched in */
static void linux_port_block_thread(thread_t *thread)
{
    linux_port_lock_region_enter(thread);
    linux_port_park(thread);
    linux_port_lock_region_exit(thread);
}

/* Stops a thread whose task is being switched out while it runs, and returns once it has
 * stopped, or false if scheduling has been halted meanwhile. With s_port_mutex held, from
 * any thread but the one stopped. */
static bool linux_port_stop_thread(thread_t *thread)
{
    __atomic_store_n(&thread->stop_requested, true, __ATOMIC_RELEASE);
    const int err = pthread_kill(thread->pthread, LINUX_PORT_STOP_SIGNAL);

    /* Not cancelled while it holds s_port_mutex, if a task's thread makes the switch */
    int cancel_state;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
    pthread_mutex_lock(&s_stop_mutex);
    while (err == 0 && __atomic_load_n(&thread->running, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&s_halted, __ATOMIC_SEQ_CST)) {
            /* A crash handler may hold the thread: it is left as it is */
            __atomic_store_n(&thread->stop_requested, false, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&s_stop_mutex);
            pthread_setcancelstate(cancel_state, NULL);
            return false;
        }
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 10 * 1000 * 1000;
        if (deadline.tv_nsec >= 1000 * 1000 * 1000) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000 * 1000 * 1000;
        }
        pthread_cond_timedwait(&s_stop_cond, &s_stop_mutex, &deadline);
    }
    /* Or the thread is gone */
    __atomic_store_n(&thread->running, false, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&s_stop_mutex);
    pthread_setcancelstate(cancel_state, NULL);
    return true;
}

static void linux_port_lock_thread_map(void)
{
    linux_port_lock_region_enter(linux_port_this_thread());
    pthread_mutex_lock(&s_thread_map_mutex);
}

static void linux_port_unlock_thread_map(void)
{
    pthread_mutex_unlock(&s_thread_map_mutex);
    linux_port_lock_region_exit(linux_port_this_thread());
}

static void linux_port_register_thread(TaskHandle_t handle, thread_t *thread)
{
    if (handle == NULL) {
        return;
    }

    task_thread_node_t *node = malloc(sizeof(task_thread_node_t));
    if (!node) {
        linux_port_fatal_error("Failed to allocate thread map node", -1);
    }

    node->handle = handle;
    node->thread = thread;

    linux_port_lock_thread_map();
    SLIST_INSERT_HEAD(&s_task_thread_list, node, next);
    linux_port_unlock_thread_map();
}

/* handle is the key the thread was registered with: the task's top of stack, which its TCB
 * holds first, not the TCB itself */
static void linux_port_unregister_thread(TaskHandle_t handle)
{
    if (handle == NULL) {
        return;
    }

    linux_port_lock_thread_map();

    task_thread_node_t *cur_node = SLIST_FIRST(&s_task_thread_list);
    task_thread_node_t *prev_node = NULL;

    while (cur_node) {
        if (cur_node->handle == handle) {
            if (prev_node) {
                prev_node->next.sle_next = SLIST_NEXT(cur_node, next);
            } else {
                SLIST_REMOVE_HEAD(&s_task_thread_list, next);
            }

            /* Freed once the lock is released: an allocator may itself enter a critical
             * section, which looks up the calling thread under this lock. */
            linux_port_unlock_thread_map();
            free(cur_node);
            return;
        }

        prev_node = cur_node;
        cur_node = SLIST_NEXT(cur_node, next);
    }

    linux_port_unlock_thread_map();
}

static thread_t *linux_port_get_thread_from_handle(TaskHandle_t handle)
{
    if (handle == NULL) {
        return NULL;
    }

    linux_port_lock_thread_map();
    task_thread_node_t *node = NULL;
    SLIST_FOREACH(node, &s_task_thread_list, next) {
        if (node->handle == (TaskHandle_t)(*(StackType_t **)(handle))) {
            thread_t *t = node->thread;
            linux_port_unlock_thread_map();
            return t;
        }
    }
    linux_port_unlock_thread_map();
    return NULL;
}

BaseType_t xPortGetTaskThread(void *xTask, pthread_t *pxThread)
{
    if (xTask == NULL) {
        return pdFALSE;
    }

    thread_t *self = linux_port_lock_region_enter(linux_port_this_thread());
    const bool locked = pthread_mutex_trylock(&s_thread_map_mutex) == 0;
    const TaskHandle_t key = (TaskHandle_t)(*(StackType_t **)xTask);
    BaseType_t found = pdFALSE;
    task_thread_node_t *node = NULL;
    SLIST_FOREACH(node, &s_task_thread_list, next) {
        if (node->handle == key) {
            *pxThread = node->thread->pthread;
            found = pdTRUE;
            break;
        }
    }
    if (locked) {
        pthread_mutex_unlock(&s_thread_map_mutex);
    }
    linux_port_lock_region_exit(self);
    return found;
}

static thread_t *linux_port_get_calling_thread(void)
{
    pthread_t self = pthread_self();
    linux_port_lock_thread_map();
    task_thread_node_t *node = NULL;
    SLIST_FOREACH(node, &s_task_thread_list, next) {
        if (pthread_equal(node->thread->pthread, self)) {
            thread_t *thread = node->thread;
            linux_port_unlock_thread_map();
            return thread;
        }
    }
    linux_port_unlock_thread_map();
    return NULL;
}

pthread_t linux_port_get_scheduled_task_pthread(void)
{
    thread_t *thread = linux_port_get_thread_from_handle(xTaskGetCurrentTaskHandle());
    return thread ? thread->pthread : pthread_self();
}

/* A cleanup handler of a task's thread, run as it is cancelled or returns. Clearing the key
 * ends vPortDeferSwitches() and vPortAllowSwitches() for the thread before its thread-local
 * storage is released, which frees memory and would otherwise reach them, and through them
 * that storage again. A thread that has gone runs its task no more, for a thread stopping it. */
static void linux_port_thread_exiting(void *arg)
{
    thread_t *thread = arg;
    pthread_setspecific(s_thread_key, NULL);
    pthread_mutex_lock(&s_stop_mutex);
    __atomic_store_n(&thread->running, false, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_stop_cond);
    pthread_mutex_unlock(&s_stop_mutex);
}

static void *linux_port_task_runner(void *arg)
{
    /* Allow this thread to be cancelled */
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);

    thread_t *thread = arg;

    /* set the flag showing that this is a freertos task */
    s_in_freertos_task = true;
    s_in_isr = false;
    /* Last: until a task's key is set vPortDeferSwitches() does nothing, so the allocation of
     * the port's thread-local flags above, on the thread's first access to each, cannot reach
     * vPortEnterCritical() or vPortYield(), which read them. */
    pthread_setspecific(s_thread_key, thread);

    /* setup the backtrace signal. ONLY triggered before abort so
     * it will not interfere with the simulation while its running */
    linux_port_setup_backtrace_signal();

    /* Whatever the mask of the thread that created it */
    sigset_t stop_signal;
    sigemptyset(&stop_signal);
    sigaddset(&stop_signal, LINUX_PORT_STOP_SIGNAL);
    pthread_sigmask(SIG_UNBLOCK, &stop_signal, NULL);

    /* Block until the task is first switched in, then run the task body. */
    pthread_cleanup_push(linux_port_thread_exiting, thread);
    linux_port_block_thread(thread);
    thread->pxCode(thread->pvParams);
    pthread_cleanup_pop(1);

    return NULL;
}

static BaseType_t linux_port_increment_tick(void)
{
    return xTaskIncrementTick();
}

static uint64_t linux_port_get_time_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void linux_port_switch_context(TaskHandle_t current_task_hdl)
{
    pthread_mutex_lock(&s_port_mutex);

    thread_t *current_thread = linux_port_get_thread_from_handle(current_task_hdl);
    const bool self_switch = current_thread != NULL && current_thread == linux_port_this_thread();

    /* Stop the running task's thread, unless it is the one switching, before its task may
     * be switched out: a task's thread runs it only while it is the current task, as a task
     * reading which task is current expects. Inside vPortDeferSwitches() the switch waits
     * for the task to leave it instead. */
    if (!self_switch && current_thread != NULL && __atomic_load_n(&current_thread->running, __ATOMIC_RELAXED)) {
        if (__atomic_load_n(&current_thread->switch_deferrals, __ATOMIC_RELAXED) != 0) {
            if (!current_thread->switch_deferred) {
                current_thread->switch_deferred_since_ns = linux_port_get_time_ns();
                current_thread->switch_deferred = true;
            }
            pthread_mutex_unlock(&s_port_mutex);
            return;
        }
        if (!linux_port_stop_thread(current_thread)) {
            pthread_mutex_unlock(&s_port_mutex);
            return;
        }
    }

    /* get the task that should be scheduled next */
    vTaskSwitchContext();

    /* get the new task to schedule and the associated thread item */
    TaskHandle_t next_task_hdl = xTaskGetCurrentTaskHandle();
    thread_t *next_thread = linux_port_get_thread_from_handle(next_task_hdl);

    /* The task switching itself out parks once it releases s_port_mutex */
    if (self_switch && next_thread != current_thread) {
        __atomic_store_n(&current_thread->running, false, __ATOMIC_RELAXED);
    }

    /* Switch the next task in, or the stopped one in again. Its thread is parked, or on its
     * way to park. */
    if (next_thread != NULL && !__atomic_load_n(&next_thread->running, __ATOMIC_RELAXED)) {
        __atomic_store_n(&next_thread->running, true, __ATOMIC_RELEASE);
        event_signal(next_thread->ev);
    }

    if (!s_scheduler_started) {
        s_scheduler_started = true;
    }

    /* fill the name of the task in the thread item if not done already. */
    if (next_thread && next_thread->name == NULL) {
        /* fill the name of the thread now */
        next_thread->name = pcTaskGetName(next_task_hdl);
    }

    /* fill the name of the task in the thread item if not done already. */
    if (current_thread && current_thread->name == NULL) {
        /* fill the name of the thread now */
        current_thread->name = pcTaskGetName(current_task_hdl);
    }

    pthread_mutex_unlock(&s_port_mutex);
}

static void linux_port_record_deferred_switch(uint64_t waited_ns)
{
    uint64_t waited_us_64 = waited_ns / 1000;
    uint32_t waited_us = waited_us_64 > UINT32_MAX ? UINT32_MAX : (uint32_t)waited_us_64;
    uint32_t bucket = 0;

    for (uint32_t limit_us = 10; bucket < portSWITCH_DEFERRAL_BUCKETS - 1 && waited_us >= limit_us; limit_us *= 10) {
        bucket++;
    }
    __atomic_add_fetch(&s_switch_deferral_stats.ulSwitches, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_switch_deferral_stats.ulWaited[bucket], 1, __ATOMIC_RELAXED);
    if (waited_us > __atomic_load_n(&s_switch_deferral_stats.ulLongestUs, __ATOMIC_RELAXED)) {
        __atomic_store_n(&s_switch_deferral_stats.ulLongestUs, waited_us, __ATOMIC_RELAXED);
    }
}

void vPortGetSwitchDeferralStats(PortSwitchDeferralStats_t *pxStats)
{
    pxStats->ulSwitches = __atomic_load_n(&s_switch_deferral_stats.ulSwitches, __ATOMIC_RELAXED);
    for (uint32_t bucket = 0; bucket < portSWITCH_DEFERRAL_BUCKETS; bucket++) {
        pxStats->ulWaited[bucket] = __atomic_load_n(&s_switch_deferral_stats.ulWaited[bucket], __ATOMIC_RELAXED);
    }
    pxStats->ulLongestUs = __atomic_load_n(&s_switch_deferral_stats.ulLongestUs, __ATOMIC_RELAXED);
}

/* A switch the tick or an interrupt makes: if one is required, as the first is, to start the
 * first task */
static void linux_port_preempt(TaskHandle_t current_task_hdl, bool switch_required)
{
    if (switch_required || !s_scheduler_started) {
        linux_port_switch_context(current_task_hdl);
    }
}

void vPortHaltScheduling(void)
{
    __atomic_store_n(&s_halted, true, __ATOMIC_SEQ_CST);
}

static void *linux_port_scheduler_runner(void *arg)
{
    (void)arg;

    while (1) {
        /* sleep for a period of 1 tick */
        usleep(FREERTOS_SIM_TICK_PERIOD_US);

        /* Lock the port mutex. This will block while any task is in a
         * critical section, ensuring ticks don't preempt critical code. */
        pthread_mutex_lock(&s_port_mutex);
        if (__atomic_load_n(&s_halted, __ATOMIC_SEQ_CST)) {
            pthread_mutex_unlock(&s_port_mutex);
            continue;
        }

        /* get the task that is currently scheduled */
        TaskHandle_t current_task_hdl = xTaskGetCurrentTaskHandle();

        /* increment the freertos tick */
        BaseType_t switch_required = linux_port_increment_tick();

        /* schedule a new task, and schedule out the currently running one */
        linux_port_preempt(current_task_hdl, switch_required != pdFALSE);

        pthread_mutex_unlock(&s_port_mutex);
    }
    return NULL;
}

void vPortSetInterruptHandler(uint32_t ulInterruptNumber, uint32_t (*pvHandler)(void))
{
    configASSERT(ulInterruptNumber < portMAX_INTERRUPTS);
    __atomic_store_n(&s_interrupt_handlers[ulInterruptNumber], pvHandler, __ATOMIC_SEQ_CST);
}

void vPortGenerateSimulatedInterrupt(uint32_t ulInterruptNumber)
{
    configASSERT(ulInterruptNumber < portMAX_INTERRUPTS);
    thread_t *self = linux_port_lock_region_enter(linux_port_this_thread());
    pthread_mutex_lock(&s_interrupt_mutex);
    __atomic_fetch_or(&s_pending_interrupts, 1UL << ulInterruptNumber, __ATOMIC_SEQ_CST);
    pthread_cond_signal(&s_interrupt_cond);
    pthread_mutex_unlock(&s_interrupt_mutex);
    linux_port_lock_region_exit(self);
}

static void *linux_port_interrupt_runner(void *arg)
{
    (void)arg;
    s_in_isr = true;

    while (1) {
        pthread_mutex_lock(&s_interrupt_mutex);
        while (__atomic_load_n(&s_pending_interrupts, __ATOMIC_SEQ_CST) == 0) {
            pthread_cond_wait(&s_interrupt_cond, &s_interrupt_mutex);
        }
        pthread_mutex_unlock(&s_interrupt_mutex);

        /* Blocks while any task is in a critical section. Interrupts raised meanwhile are
         * taken together. */
        pthread_mutex_lock(&s_port_mutex);
        if (__atomic_load_n(&s_halted, __ATOMIC_SEQ_CST)) {
            pthread_mutex_unlock(&s_port_mutex);
            usleep(FREERTOS_SIM_TICK_PERIOD_US);
            continue;
        }

        TaskHandle_t current_task_hdl = xTaskGetCurrentTaskHandle();
        s_isr_switch_required = false;
        uint32_t pending = __atomic_exchange_n(&s_pending_interrupts, 0, __ATOMIC_SEQ_CST);
        for (uint32_t interrupt = 0; pending != 0; interrupt++, pending >>= 1) {
            uint32_t (*handler)(void) = __atomic_load_n(&s_interrupt_handlers[interrupt], __ATOMIC_SEQ_CST);
            if ((pending & 1) != 0 && handler != NULL && handler() != pdFALSE) {
                s_isr_switch_required = true;
            }
        }

        /* Before the scheduler starts, the first tick picks the task to run. */
        if (s_isr_switch_required && s_scheduler_started) {
            linux_port_preempt(current_task_hdl, true);
        }

        pthread_mutex_unlock(&s_port_mutex);
    }
    return NULL;
}

StackType_t *pxPortInitialiseStack(StackType_t *pxTopOfStack,
                                   StackType_t *pxEndOfStack,
                                   TaskFunction_t pxCode,
                                   void *pvParameters)
{
    pthread_attr_t thread_attr;
    size_t thread_stack_size;

    /* Store the thread data at the start of the stack. */
    thread_stack_size = (pxTopOfStack - pxEndOfStack) * sizeof(*pxTopOfStack);
    pthread_attr_init(&thread_attr);
    if (pthread_attr_setstack(&thread_attr, pxEndOfStack, thread_stack_size) != 0) {
        /* macOS takes only a page-aligned stack of whole pages, so there the thread runs on a
         * stack of its own and never writes the task's. The top word is marked so that a stack
         * high water mark, which reads up from the bottom to the first byte that is not the
         * fill byte, stops inside the task's stack rather than past its end. */
        *pxTopOfStack = 0;
    }

    pthread_once(&s_thread_key_once, linux_port_create_thread_key);

    thread_t *thread = malloc(sizeof(thread_t));
    if (!thread) {
        linux_port_fatal_error("Failed to allocate thread metadata", -1);
    }
    thread->name = NULL; // this will be filled later when we know about the task name
    thread->pxCode = pxCode;
    thread->pvParams = pvParameters;
    thread->is_dying = false;
    thread->yield_needed = false;
    thread->ev = event_create();
    thread->running = false;
    thread->stop_requested = false;
    thread->lock_depth = 0;
    thread->switch_deferrals = 0;
    thread->switch_deferred = false;
    thread->switch_deferred_since_ns = 0;

    linux_port_register_thread((TaskHandle_t)pxTopOfStack, thread);

    /* create the thread associated with the task being created. pthread_create() takes locks
     * of the host's: on macOS that of its list of threads, which pthread_kill() takes too. */
    vPortDeferSwitches();
    const int ret = pthread_create(&thread->pthread, &thread_attr, linux_port_task_runner, thread);
    vPortAllowSwitches();
    if (ret != 0) {
        linux_port_fatal_error("pthread_create", ret);
    }
    return pxTopOfStack;
}

BaseType_t xPortStartScheduler(void)
{
    /* set the port mutex to be recursive. Must be done before
     * vPortEnableInterrupts() which calls vPortExitCritical(). */
    linux_port_initialize_mutexes();

    /* Before any task is switched in, and so may be stopped */
    linux_port_setup_stop_signal();

    /* enable interrupt that were disabled in vTaskStartScheduler */
    vPortEnableInterrupts();

    /* init the cooperative syscall layer (sets stdio non-blocking).
     * Provided by VFS component; weak no-op when VFS is not linked. */
    freertos_linux_coop_syscalls_init();

    /* Start scheduler thread */
    int ret = pthread_create(&s_scheduler_thread, NULL, linux_port_scheduler_runner, NULL);
    if (ret != 0) {
       linux_port_fatal_error("pthread_create", ret);
    }

    /* Start the thread that takes simulated interrupts */
    ret = pthread_create(&s_interrupt_thread, NULL, linux_port_interrupt_runner, NULL);
    if (ret != 0) {
        linux_port_fatal_error("pthread_create", ret);
    }

    /* Should never return */
    pthread_join(s_scheduler_thread, NULL);

    return 0;
}

void vPortEndScheduler(void)
{
    exit(0);
}

void vPortEnterCritical(void)
{
    if (!s_scheduler_started) {
        return;
    }

    pthread_mutex_lock(&s_port_mutex);

    /* Non-FreeRTOS thread or recursive enter: just bump the counter.
     * The mutex is already held (recursive lock succeeds for same thread). */
    if (!linux_port_in_freertos_task() || s_ux_critical_nesting > 0) {
        s_ux_critical_nesting++;
        return;
    }

    /* First enter from a FreeRTOS task: ensure we're the scheduled task.
     * If not, release the mutex, block until the scheduler switches to us,
     * then re-acquire. A thread whose task has been deleted and forgotten
     * enters as a non-FreeRTOS thread does. */
    thread_t *calling_thread = linux_port_get_calling_thread();
    while (calling_thread != NULL) {
        thread_t *scheduled_thread = linux_port_get_thread_from_handle(xTaskGetCurrentTaskHandle());
        if (calling_thread == scheduled_thread && !calling_thread->is_dying) {
            break;
        }
        /* A task deleting itself is switched out here, and its thread is cancelled as it parks */
        if (calling_thread == scheduled_thread) {
            linux_port_switch_context(xTaskGetCurrentTaskHandle());
        }
        __atomic_store_n(&calling_thread->running, false, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&s_port_mutex);
        linux_port_block_thread(calling_thread);
        pthread_mutex_lock(&s_port_mutex);
    }

    s_ux_critical_nesting = 1;
}

void vPortExitCritical(void)
{
    if (!s_scheduler_started || s_ux_critical_nesting == 0) {
        return;
    }

    s_ux_critical_nesting--;

    /* Check for deferred yield on final exit from a FreeRTOS task */
    if (s_ux_critical_nesting == 0 && linux_port_in_freertos_task()) {
        thread_t *calling_thread = linux_port_get_calling_thread();
        if (calling_thread && calling_thread->yield_needed) {
            calling_thread->yield_needed = false;
            pthread_mutex_unlock(&s_port_mutex);
            vPortYield();
            return;
        }
    }

    pthread_mutex_unlock(&s_port_mutex);
}

static void linux_port_create_thread_key(void)
{
    if (pthread_key_create(&s_thread_key, NULL) != 0) {
        linux_port_fatal_error("pthread_key_create", -1);
    }
    __atomic_store_n(&s_thread_key_created, true, __ATOMIC_RELEASE);
}

static thread_t *linux_port_this_thread(void)
{
    /* No key before the first task is created, and no task to find */
    if (!__atomic_load_n(&s_thread_key_created, __ATOMIC_ACQUIRE)) {
        return NULL;
    }
    return pthread_getspecific(s_thread_key);
}

void vPortDeferSwitches(void)
{
    thread_t *thread = linux_port_this_thread();
    if (thread == NULL) {
        return;
    }

    /* Nested: the task is running, and the tick does not switch it out. */
    unsigned deferrals = __atomic_load_n(&thread->switch_deferrals, __ATOMIC_RELAXED);
    if (deferrals != 0) {
        __atomic_store_n(&thread->switch_deferrals, deferrals + 1, __ATOMIC_RELAXED);
        return;
    }

    /* In a critical section, so that a switch the tick or an interrupt makes meanwhile either
     * comes first, and the task's thread is stopped before it takes the lock, or sees that
     * the switch is to wait. */
    vPortEnterCritical();
    __atomic_store_n(&thread->switch_deferrals, 1, __ATOMIC_RELAXED);
    vPortExitCritical();
}

void vPortAllowSwitches(void)
{
    thread_t *thread = linux_port_this_thread();
    if (thread == NULL) {
        return;
    }

    unsigned deferrals = __atomic_load_n(&thread->switch_deferrals, __ATOMIC_RELAXED);
    if (deferrals != 1) {
        if (deferrals > 1) {
            __atomic_store_n(&thread->switch_deferrals, deferrals - 1, __ATOMIC_RELAXED);
        }
        return;
    }

    vPortEnterCritical();
    __atomic_store_n(&thread->switch_deferrals, 0, __ATOMIC_RELAXED);
    if (thread->switch_deferred) {
        thread->switch_deferred = false;
        linux_port_record_deferred_switch(linux_port_get_time_ns() - thread->switch_deferred_since_ns);
        /* Made as the critical section ends: this one, or the outermost one the task is in. */
        thread->yield_needed = true;
    }
    vPortExitCritical();
}

/* Handle the case where the calling pthread is not a registered FreeRTOS task.
 * If the calling thread has been deleted but is still the scheduled task,
 * perform a context switch. Otherwise just release the mutex and return.
 * Returns true if the caller should return early. */
static bool linux_port_handle_deleted_task(TaskHandle_t scheduled_task_hdl,
                                           thread_t *calling_thread)
{
    if (calling_thread != NULL) {
        return false;
    }

    thread_t *scheduled_thread = linux_port_get_thread_from_handle(scheduled_task_hdl);
    if (scheduled_thread == NULL) {
        linux_port_switch_context(scheduled_task_hdl);
    }
    pthread_mutex_unlock(&s_port_mutex);
    return true;
}

void vPortYield(void)
{
    /* portYIELD_FROM_ISR() in a simulated interrupt's handler */
    if (s_in_isr) {
        s_isr_switch_required = true;
        return;
    }

    pthread_mutex_lock(&s_port_mutex);

    thread_t *calling_thread = linux_port_get_calling_thread();
    TaskHandle_t scheduled_task_hdl = xTaskGetCurrentTaskHandle();

    if (linux_port_handle_deleted_task(scheduled_task_hdl, calling_thread)) {
        return;
    }

    /* If in a critical section, defer the yield until the section exits. */
    if (s_ux_critical_nesting != 0) {
        calling_thread->yield_needed = true;
        pthread_mutex_unlock(&s_port_mutex);
        return;
    }

    /* Hand the CPU to the next ready task right now (mimics PendSV on real
     * hardware). A task already switched out has only to park. */
    if (calling_thread == linux_port_get_thread_from_handle(scheduled_task_hdl)) {
        linux_port_switch_context(scheduled_task_hdl);
    } else {
        __atomic_store_n(&calling_thread->running, false, __ATOMIC_RELAXED);
    }
    const bool switched_out = !__atomic_load_n(&calling_thread->running, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&s_port_mutex);

    /* If another task was switched in, block until this one is again */
    if (switched_out) {
        linux_port_block_thread(calling_thread);
    }
}

void vPortYieldWithinApi(void)
{
    vPortYield();
}

void vPortSuspendScheduler(void)
{
    /* scheduled out task trying to suspend the scheduler should get blocked here */
    pthread_mutex_lock(&s_port_mutex);

   /* get the metadata of the pthread calling this function */
    thread_t *calling_thread = linux_port_get_calling_thread();

    /* get the thread metadata from the scheduled task */
    TaskHandle_t scheduled_task_hdl = xTaskGetCurrentTaskHandle();

    if (linux_port_handle_deleted_task(scheduled_task_hdl, calling_thread)) {
        return;
    }

    thread_t *scheduled_thread = linux_port_get_thread_from_handle(scheduled_task_hdl);
    if (calling_thread != scheduled_thread) {
        pthread_mutex_unlock(&s_port_mutex);
        vPortYield();
        return;
    }
    pthread_mutex_unlock(&s_port_mutex);
}

void vPortDisableInterrupts(void)
{
    vPortEnterCritical();
}

void vPortEnableInterrupts(void)
{
    vPortExitCritical();
}

BaseType_t xPortSetInterruptMask(void)
{
    vPortEnterCritical();
    return pdTRUE;
}

void vPortClearInterruptMask(BaseType_t xMask)
{
    vPortExitCritical();
}

void vPortThreadDying(void *pxTaskToDelete, volatile BaseType_t *pxPendYield)
{
    pthread_mutex_lock(&s_port_mutex);

    thread_t *thread = linux_port_get_thread_from_handle((TaskHandle_t)pxTaskToDelete);
    if (thread == NULL) {
        pthread_mutex_unlock(&s_port_mutex);
        return;
    }

    /* Mark the thread as dying, cancel the thread. the pthread
     * will be stopped on next cancellation point. Do not remove the
     * thread item from the list since it will be done in vPortCancelThread */
    thread->is_dying = true;
    pthread_cancel(thread->pthread);

    pthread_mutex_unlock(&s_port_mutex);
}

#if CONFIG_FREERTOS_TLSP_DELETION_CALLBACKS
static void vPortTLSPointersDelCb(void *pxTCB)
{
    StaticTask_t *tcb = (StaticTask_t *)pxTCB;
    TlsDeleteCallbackFunction_t *pvDelCbs = (TlsDeleteCallbackFunction_t *)(&tcb->pvDummy15[configNUM_THREAD_LOCAL_STORAGE_POINTERS / 2]);

    for (int x = 0; x < (configNUM_THREAD_LOCAL_STORAGE_POINTERS / 2); x++) {
        if (pvDelCbs[x] != NULL) {
            pvDelCbs[x](x, tcb->pvDummy15[x]);
        }
    }
}
#endif /* CONFIG_FREERTOS_TLSP_DELETION_CALLBACKS */

void vPortCancelThread(void *pxTaskToDelete)
{
    pthread_mutex_lock(&s_port_mutex);

#if CONFIG_FREERTOS_TLSP_DELETION_CALLBACKS
    vPortTLSPointersDelCb(pxTaskToDelete);
#endif

    thread_t *thread = linux_port_get_thread_from_handle((TaskHandle_t)pxTaskToDelete);
    if (!thread) {
        pthread_mutex_unlock(&s_port_mutex);
        return;
    }

    if (thread->is_dying) {
        /* vPortThreadDying already called */
    } else {
        thread->is_dying = true;
        pthread_cancel(thread->pthread);
    }

    /* Save fields and unregister while holding the lock. */
    pthread_t pt = thread->pthread;
    event_t *ev = thread->ev;
    linux_port_unregister_thread((TaskHandle_t)(*(StackType_t **)pxTaskToDelete));

    /* Release the mutex before joining – the dying thread may need the
     * scheduler (which also takes s_port_mutex) to reach a cancellation
     * point. */
    pthread_mutex_unlock(&s_port_mutex);

    pthread_join(pt, NULL);
    event_delete(ev);
    free(thread);
}

void vPortSetStackWatchpoint(void *pxStackStart)
{
}

#if ( CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS )
configRUN_TIME_COUNTER_TYPE xPortGetRunTimeCounterValue( void )
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return ( configRUN_TIME_COUNTER_TYPE ) ( ( ( uint64_t ) ts.tv_sec * 1000000ULL ) +
                                            ( ( uint64_t ) ts.tv_nsec / 1000ULL ) );
}
#endif /* CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS */
